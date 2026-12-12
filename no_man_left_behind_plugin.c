// No Man Left Behind: Door Kickers 2 mod, Modloader (dk2ml) plugin.
// When the mission's objectives are done but troopers are down (KIA or incapacitated), the mission continues:
// every fallen trooper must be secured by a standing trooper staying within SECURE_RADIUS for SECURE_MS first.
//
// The game decides win/lose in Scenario_Server::Evaluate (about 60 times a second). A safe post-hook turns a win into
// STATE_INITIAL ("mission continues") while anyone is left behind, so the game's code is never patched.
// Cues: the nearest standing trooper calls "man down", and the objectives panel switches to
// "Objectives complete / Retrieve fallen comrades (n/m)" and pops open for a few seconds whenever that changes.
// The pop works like hovering the panel's info button: during the panel's own update only, the GUI's hover item
// is set to that button, then put back.
// While a fallen trooper is being secured, a world-text label on the body counts down the seconds left ("Securing 7s").
// It is one of the game's own text effects (RenderFX of type text, drawn by GameRenderer::RenderSceneTexts), created,
// updated and ended from the GUI hook (the render side), never from the win check.
// With Charlie Mike installed, its objective (hostages escorted, HVT or VIP extracted) must also be met before the
// mission is held: asked through Charlie Mike's dk2ml interface, so it works whichever mod's hook runs first.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dk2ml/dk2ml.h"

DK2ML_PLUGIN_MANIFEST(1, "No Man Left Behind", "1.1.0", "patman124", "", 114);

#define SECURE_RADIUS 2.0f      // metres
#define SECURE_MS     10000     // mission time a standing trooper must stay with the fallen one
#define MAX_STEP_MS   50        // cap per update, so a clock jump can't secure anyone at once
#define INCAP_HEALTH  -10000.0f // the game's health value for an incapacitated human
#define PANEL_SHOW_MS 5000      // how long the objectives panel pops open
#define MAXT          64

static const DK2ML_API *g_api;

// ---- game names (all resolved in DK2ML_PluginInit)
static void   *g_evaluate, *g_briefing;
static BYTE  **g_gameServer, **g_guiManager;
static BYTE   *g_humans;                  // Human_Server::typeList
static const char **g_conditions;         // sScenario::szScenarioTypeConditions (objective text per mission type)
typedef void (*fn_voice)(BYTE *human, uint32_t hash, char flag, int ms);
typedef void (*fn_set_state)(BYTE *checkbox, int state, char flag);
static fn_voice PlayVoiceline;
static fn_set_state CheckboxSetState;
typedef BYTE *(*fn_create_fx)(BYTE *renderer);
static fn_create_fx CreateRenderFX;
typedef char (*fn_change_text)(BYTE *staticText, const char *text);
static fn_change_text ChangeText;
static BYTE **g_renderer;
static int32_t FX_TYPE, FX_STATE, FX_OWNER, FX_TOTAL, FX_RO, FX_AFTERCC, FX_TEXT;
static int32_t L_HEAD, L_NEXT, L_OWNER, H_LINK, H_TYPE, E_ID, E_HEALTH, E_ORIGIN, GS_TIME, GS_DT;
static int32_t GC_MAP, MAP_SCENARIO, SC_TYPE, MGR_HOVER;
static int32_t GUI_INFO, GUI_INFO_FULL, GUI_SHOW_TOGGLE, IT_CHILDREN, IT_NAME, HS_HASH;
static int32_t GL_HEAD, GL_NEXT, GL_OWNER;   // LinkedList<GUI::Item>
static int64_t g_goodguy, g_win, g_initial, g_checked;

// ---- mission state (written by the win check, read by the GUI hook)
static struct { uint32_t id; int secured; int timer; float x, z; uint32_t helper; } g_fallen[MAXT];   // helper: nearest standing trooper in range
static int g_nfallen;
static volatile LONG g_retrieval;     // objectives done, waiting for the fallen to be secured
static volatile LONG g_popPanel;      // ask the GUI to pop the objectives panel open
static int g_popLeft;                 // GUI side: ms of unpaused play left to show the panel
static volatile ULONGLONG g_lastEval; // wall time of the last win check (none for a while = not in a mission)
static uint32_t g_lastTime;
static int g_textType = -1;           // mission type whose objective text we replaced
static const char *g_textOrig;
static BYTE *g_textMap;               // map the objective text was replaced for
static char g_text[2][160]; static int g_textBuf;

static uint32_t fnv1a(const char *s) {   // the game's HashedString hash
    uint32_t h = 0x811c9dc5u;
    while (*s) { h ^= (BYTE)*s++; h *= 0x1000193u; }
    return h;
}

// ---------------------------------------------------------------- objective text
static void put_text(int type, const char *text) {   // the table is read-only memory: unlock the slot to write it
    const char **slot = &g_conditions[type];
    DWORD old;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) { g_api->Log("could not change the objective text (error %lu)", GetLastError()); return; }
    *slot = text;
    VirtualProtect(slot, sizeof *slot, old, &old);
}

static void restore_text(void) {
    if (g_textType >= 0) put_text(g_textType, g_textOrig);
    g_textType = -1;
}

static void set_text(int secured, int total) {
    BYTE *gs = *g_gameServer, *map = gs ? *(BYTE **)(gs + GC_MAP) : NULL;
    if (!map) return;
    int type = *(int32_t *)(map + MAP_SCENARIO + SC_TYPE);
    if (type < 0 || type > 64) return;
    if (g_textType != type) { restore_text(); g_textOrig = g_conditions[type]; g_textType = type; }
    g_textMap = map;
    char *buf = g_text[g_textBuf ^= 1];   // two buffers, so the GUI never reads one mid-write
    snprintf(buf, sizeof g_text[0], "     Objectives complete\nRetrieve fallen comrades (%d/%d)", secured, total);
    put_text(type, buf);
}

static struct { uint32_t fallen; BYTE *fx; } g_label[MAXT];   // countdown labels shown (GUI side)
static int g_nlabel;

static void reset(const char *why) {
    if (g_retrieval || g_nfallen) g_api->Log("reset (%s)", why);
    g_nfallen = 0; g_retrieval = 0; g_popPanel = 0;
    g_nlabel = 0;   // a new or restarted mission starts with no FX
    restore_text();
}

// ---------------------------------------------------------------- troopers
static int find(uint32_t id) {
    for (int i = 0; i < g_nfallen; i++) if (g_fallen[i].id == id) return i;
    return -1;
}

static struct { BYTE *h; float x, z; } g_up[MAXT];
static int g_nup;

// The nearest standing trooper to (x, z) calls "man down".
static void man_down_call(float x, float z) {
    BYTE *best = NULL; float bd = 1e30f;
    for (int k = 0; k < g_nup; k++) {
        float dx = g_up[k].x - x, dz = g_up[k].z - z, d = dx * dx + dz * dz;
        if (d < bd) { bd = d; best = g_up[k].h; }
    }
    if (best && PlayVoiceline) PlayVoiceline(best, fnv1a("VOX_TRPR_MANDOWN"), 1, 5000);
}

// Refresh the fallen list from the game and run the secure timers. Returns how many are still unsecured.
static int update(int dt, int *securedNow) {
    g_nup = 0;
    BYTE *n = *(BYTE **)(g_humans + L_NEXT), *head = *(BYTE **)(g_humans + L_HEAD);
    for (int guard = 0; n && n != head && guard < 4096; guard++) {
        BYTE *h = *(BYTE **)(n + L_OWNER);
        if (!h) break;
        n = *(BYTE **)(h + H_LINK + L_NEXT);
        if (*(int32_t *)(h + H_TYPE) != (int32_t)g_goodguy) continue;
        uint32_t id = *(uint32_t *)(h + E_ID);
        float hp = *(float *)(h + E_HEALTH), *o = (float *)(h + E_ORIGIN);
        int i = find(id);
        if (hp > 0.0f) {                       // standing (includes revived by a medkit)
            if (g_nup < MAXT) { g_up[g_nup].h = h; g_up[g_nup].x = o[0]; g_up[g_nup].z = o[2]; g_nup++; }
            if (i >= 0) {
                g_api->Log("trooper %u is back on their feet", id);
                g_fallen[i] = g_fallen[--g_nfallen];
            }
        } else if (i < 0 && g_nfallen < MAXT) {
            g_api->Log("trooper %u is down (%s)", id, hp == INCAP_HEALTH ? "incapacitated" : "KIA");
            g_fallen[g_nfallen].id = id; g_fallen[g_nfallen].secured = 0; g_fallen[g_nfallen].timer = 0;
            g_fallen[g_nfallen].x = o[0]; g_fallen[g_nfallen].z = o[2]; g_nfallen++;
        } else if (i >= 0) { g_fallen[i].x = o[0]; g_fallen[i].z = o[2]; }
    }
    int left = 0;
    *securedNow = 0;
    for (int i = 0; i < g_nfallen; i++) {
        if (g_fallen[i].secured) continue;
        if (g_retrieval) {
            int nearby = 0; float bd = SECURE_RADIUS * SECURE_RADIUS;
            g_fallen[i].helper = 0;
            for (int k = 0; k < g_nup; k++) {
                float dx = g_up[k].x - g_fallen[i].x, dz = g_up[k].z - g_fallen[i].z, d = dx * dx + dz * dz;
                if (d <= bd) { bd = d; nearby = 1; g_fallen[i].helper = *(uint32_t *)(g_up[k].h + E_ID); }
            }
            g_fallen[i].timer = nearby ? g_fallen[i].timer + dt : 0;
            if (g_fallen[i].timer >= SECURE_MS) {
                g_fallen[i].secured = 1; (*securedNow)++;
                g_api->Log("trooper %u secured", g_fallen[i].id);
                continue;
            }
        }
        left++;
    }
    return left;
}

// Charlie Mike's published interface (see its source). Missing = Charlie Mike not installed or switched off.
typedef struct CharlieMike_Objective {
    uint32_t structSize;
    int (*ObjectiveMet)(void);
} CharlieMike_Objective;

// 0 while Charlie Mike is installed and its objective isn't met yet: then the game's win isn't a real win, Charlie
// Mike holds the mission itself, and we wait.
static int charlie_mike_done(void) {
    const CharlieMike_Objective *cm = g_api->GetInterface("patman124.CharlieMike.Objective", 1, NULL);
    if (!cm || cm->structSize < sizeof *cm || !cm->ObjectiveMet) return 1;
    return cm->ObjectiveMet();
}

static void EvaluatePost(DK2ML_Regs *regs, void *user) {
    (void)user;
    BYTE *gs = *g_gameServer;
    if (!gs) return;
    g_lastEval = GetTickCount64();
    uint32_t now = *(uint32_t *)(gs + GS_TIME);
    BYTE *map = *(BYTE **)(gs + GC_MAP);
    static BYTE *lastMap;
    if (now < g_lastTime || map != lastMap) reset("mission started or restarted");
    g_lastTime = now; lastMap = map;
    int dt = *(int32_t *)(gs + GS_DT);
    if (dt < 0) dt = 0;
    if (dt > MAX_STEP_MS) dt = MAX_STEP_MS;

    int securedNow, left = update(dt, &securedNow);
    if (g_retrieval && g_textType < 0 && left > 0) set_text(g_nfallen - left, g_nfallen);   // back from a pause
    if (g_retrieval && securedNow) { set_text(g_nfallen - left, g_nfallen); g_popPanel = 1; }
    if ((int32_t)regs->rax != (int32_t)g_win) return;
    if (left == 0) {
        if (g_retrieval) g_api->Log("all fallen secured - mission complete");
        g_retrieval = 0;
        restore_text();
        return;
    }
    if (!g_retrieval) {
        if (!charlie_mike_done()) return;   // not done yet by Charlie Mike's rules
        g_retrieval = 1;
        g_api->Log("objectives done, %d trooper(s) down: secure them before the mission can end", left);
        for (int i = 0; i < g_nfallen; i++) if (!g_fallen[i].secured) { man_down_call(g_fallen[i].x, g_fallen[i].z); break; }
        set_text(g_nfallen - left, g_nfallen);
        g_popPanel = 1;
    }
    DK2ML_SetResult(regs, (uint64_t)g_initial);
}

// ---------------------------------------------------------------- countdown label (GUI side)

// End our label only. State 2 = finished: the game unlinks it on its next effects update. Checked against our marker
// in case the effect already ended and was reused.
static void end_label(int w) {
    BYTE *fx = g_label[w].fx;
    if (fx && *(int32_t *)(fx + FX_TYPE) == 1 && *(int32_t *)(fx + FX_STATE) != 2 && !memcmp(fx + FX_TEXT, "Securing", 8))
        *(int32_t *)(fx + FX_STATE) = 2;
    g_label[w] = g_label[--g_nlabel];
}

// RenderFX text: up to 63 chars at m_text, then its colour (+0x40) and font name hash (+0x44), as RenderFX::SetText.
static void fx_set_text(BYTE *fx, const char *text) {
    static uint32_t font;
    if (!font) font = fnv1a("header_3");
    char *dst = (char *)(fx + FX_TEXT);
    int i = 0;
    for (; text[i] && i < 63; i++) dst[i] = text[i];
    dst[i] = 0;
    *(uint32_t *)(fx + FX_TEXT + 0x40) = 0xffffffffu;
    *(uint32_t *)(fx + FX_TEXT + 0x44) = font;
}

static void update_labels(int inMission) {
    if (!CreateRenderFX) return;
    BYTE *r = *g_renderer;
    if (!r || !inMission) return;   // paused or out of a mission: leave the labels as they are
    struct { uint32_t fallen; int ms; float x, z; } want[MAXT]; int nwant = 0;
    if (g_retrieval)
        for (int i = 0; i < g_nfallen && nwant < MAXT; i++)
            if (!g_fallen[i].secured && g_fallen[i].timer > 0) {
                want[nwant].fallen = g_fallen[i].id; want[nwant].ms = g_fallen[i].timer;
                want[nwant].x = g_fallen[i].x; want[nwant++].z = g_fallen[i].z;
            }
    for (int w = 0; w < g_nlabel; ) {          // timer reset, secured, revived or mission reset: end it
        int keep = 0;
        for (int k = 0; k < nwant && !keep; k++) keep = want[k].fallen == g_label[w].fallen;
        if (keep) { w++; continue; }
        end_label(w);
    }
    for (int k = 0; k < nwant; k++) {
        int w = 0;
        while (w < g_nlabel && g_label[w].fallen != want[k].fallen) w++;
        int secs = (SECURE_MS - want[k].ms + 999) / 1000;
        if (secs < 1) secs = 1;
        char text[32];
        snprintf(text, sizeof text, "Securing %ds", secs);
        if (w == g_nlabel) {                   // timer started: create the label on the body
            if (g_nlabel >= MAXT) continue;
            BYTE *fx = CreateRenderFX(r);
            if (!fx) continue;
            *(int32_t *)(fx + FX_TYPE) = 1;                    // text
            *(BYTE *)(fx + FX_AFTERCC) = 1;
            *(uint32_t *)(fx + FX_OWNER) = 0;                  // not tied to an entity (no fog check)
            *(int32_t *)(fx + FX_TOTAL) = 24 * 3600 * 1000;    // we end it ourselves
            *(uint32_t *)(fx + FX_RO + 0x14) |= 0x20;          // as the game does for its text effect
            float *pos = (float *)(fx + FX_RO + 0x18);
            pos[0] = want[k].x; pos[1] = 0.0f; pos[2] = want[k].z;
            *(BYTE *)(fx + FX_RO + 0x10) = 1;                  // position changed
            fx_set_text(fx, text);
            g_label[g_nlabel].fallen = want[k].fallen; g_label[g_nlabel++].fx = fx;
        } else if (strcmp((char *)(g_label[w].fx + FX_TEXT), text)) {
            fx_set_text(g_label[w].fx, text);
        }
    }
}

// ---------------------------------------------------------------- objectives panel
static BYTE *find_item(BYTE *parent, uint32_t hash, int depth) {
    if (!parent || depth > 12) return NULL;
    BYTE *list = parent + IT_CHILDREN, *n = *(BYTE **)(list + GL_NEXT), *head = *(BYTE **)(list + GL_HEAD);
    for (int guard = 0; n && n != head && guard < 512; guard++) {
        BYTE *c = *(BYTE **)(n + GL_OWNER);
        if (!c) break;
        if (*(uint32_t *)(c + IT_NAME + HS_HASH) == hash) return c;
        BYTE *r = find_item(c, hash, depth + 1);
        if (r) return r;
        n = *(BYTE **)(n + GL_NEXT);
    }
    return NULL;
}

// Before the game updates the panel: drop stale mission state outside missions, and while a pop is running, make the
// panel see the mouse on its info button (that is what keeps it open).
static int BriefingPre(DK2ML_Regs *regs, void *user) {
    (void)user;
    BYTE *gui = (BYTE *)regs->rcx, *mgr = *g_guiManager;
    regs->scratch[0] = (uint64_t)gui;
    regs->scratch[1] = 0;
    ULONGLONG now = GetTickCount64();
    BYTE *gs = *g_gameServer, *curMap = gs ? *(BYTE **)(gs + GC_MAP) : NULL;
    if (g_textType >= 0 && curMap != g_textMap) restore_text();   // left the map (a pause keeps our text)
    static ULONGLONG lastPre;
    int elapsed = lastPre ? (int)(now - lastPre) : 0;
    lastPre = now;
    if (g_popLeft > 0 && now - g_lastEval < 250) g_popLeft -= elapsed;   // counts only while the game runs
    update_labels(now - g_lastEval <= 1000);
    if (g_popPanel) { g_popLeft = PANEL_SHOW_MS; g_popPanel = 0; }
    if (g_popLeft > 0 && gui && mgr) {
        static uint32_t hb;
        if (!hb) hb = fnv1a("#scenario_extra_info_button");
        BYTE *button = find_item(*(BYTE **)(gui + GUI_INFO), hb, 0);
        if (button) {
            regs->scratch[1] = 1;
            regs->scratch[2] = (uint64_t)*(BYTE **)(mgr + MGR_HOVER);
            *(BYTE **)(mgr + MGR_HOVER) = button;
            *(BYTE *)(gui + GUI_SHOW_TOGGLE) = 1;
        }
    }
    return DK2ML_CALL_ORIGINAL;
}

// The game never ticks objectives mid-mission, so its tick image sits on the line's "-" and first letters (hud.xml);
// the leading spaces in our first line move its text past the tick, and the dash is blanked while ticked.
static BYTE *g_dash;   // the blanked dash (to put back)

// The line's dash: its child StaticText that isn't #condition_text (same class as that one, checked by vtable).
static BYTE *find_dash(BYTE *cb) {
    static uint32_t ht;
    if (!ht) ht = fnv1a("#condition_text");
    BYTE *text = NULL, *kids[8]; int n = 0;
    BYTE *list = cb + IT_CHILDREN, *node = *(BYTE **)(list + GL_NEXT), *head = *(BYTE **)(list + GL_HEAD);
    for (int guard = 0; node && node != head && guard < 64 && n < 8; guard++) {
        BYTE *c = *(BYTE **)(node + GL_OWNER);
        if (!c) break;
        if (*(uint32_t *)(c + IT_NAME + HS_HASH) == ht) text = c; else kids[n++] = c;
        node = *(BYTE **)(node + GL_NEXT);
    }
    if (!text) return NULL;
    for (int i = 0; i < n; i++) if (*(void **)kids[i] == *(void **)text) return kids[i];
    return NULL;
}

// After it: put the real hover item back, and tick "Objectives complete" (the game unticks both lines every refresh).
static void BriefingPost(DK2ML_Regs *regs, void *user) {
    (void)user;
    BYTE *gui = (BYTE *)regs->scratch[0], *mgr = *g_guiManager;
    if (regs->scratch[1] && mgr) *(BYTE **)(mgr + MGR_HOVER) = (BYTE *)regs->scratch[2];
    if (!CheckboxSetState || !gui) return;
    static uint32_t h0;
    if (!h0) h0 = fnv1a("#scenario_condition0");
    BYTE *cb = find_item(*(BYTE **)(gui + GUI_INFO_FULL), h0, 0);
    if (!cb) return;
    if (g_retrieval) {
        CheckboxSetState(cb, (int)g_checked, 0);
        if (ChangeText && !g_dash && (g_dash = find_dash(cb))) ChangeText(g_dash, "");
    } else if (g_dash) {
        if (find_dash(cb) == g_dash) ChangeText(g_dash, "-");   // same panel still: put the dash back
        g_dash = NULL;
    }
}

// ---------------------------------------------------------------- setup
// Find a byte pattern (0x100 = any byte) in the game's .text; NULL unless exactly one match.
static void *find_pattern(const uint16_t *pat, size_t n) {
    BYTE *base = (BYTE *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    void *hit = NULL;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (memcmp(sec->Name, ".text", 5)) continue;
        BYTE *p = base + sec->VirtualAddress, *end = p + sec->Misc.VirtualSize - n;
        for (; p <= end; p++) {
            size_t k = 0;
            while (k < n && (pat[k] == 0x100 || p[k] == pat[k])) k++;
            if (k == n) { if (hit) return NULL; hit = p; }
        }
    }
    return hit;
}

#define __ 0x100
static const uint16_t PAT_CREATE_FX[] = {   // GameRenderer::CreateRenderFX
    0x48,0x89,0x5c,0x24,0x18,0x48,0x89,0x6c,0x24,0x20,0x41,0x56,0x48,0x83,0xec,0x20,0x48,0x8b,0x2d,__,__,__,__,
    0x45,0x33,0xf6,0x48,0x63,0x8d,0xf0,0x00,0x00,0x00,0x85,0xc9,0x7e };
#undef __
static int fail(const char *what) { g_api->Log("not found: %s - No Man Left Behind is off", what); return 1; }

DK2ML_EXPORT int DK2ML_PluginInit(const DK2ML_API *api, const DK2ML_PluginInfo *info) {
    (void)info; g_api = api;
    struct { int32_t *out; const char *t, *f; } fields[] = {
        {&L_HEAD, "LinkedList<Human_Server>", "head"}, {&L_NEXT, "LinkedList<Human_Server>", "next"},
        {&L_OWNER, "LinkedList<Human_Server>", "owner"}, {&H_LINK, "Human_Server", "linkType"},
        {&H_TYPE, "Human_Server", "m_humanType"}, {&E_ID, "Entity_Common", "m_id"},
        {&E_HEALTH, "Entity_Common", "m_health"}, {&E_ORIGIN, "Entity_Common", "m_origin"},
        {&GS_TIME, "GameServer", "m_serverTime"}, {&GS_DT, "GameServer", "m_gameTimeFrameDT"},
        {&GC_MAP, "GameCommon", "m_pMap"}, {&MAP_SCENARIO, "Map", "m_scenario"}, {&SC_TYPE, "sScenario", "type"},
        {&MGR_HOVER, "GUIManager", "m_pHoverItem"},
        {&GUI_INFO, "GameGUI", "m_pScenarioInfo"}, {&GUI_INFO_FULL, "GameGUI", "m_pScenarioInfoFull"},
        {&GUI_SHOW_TOGGLE, "GameGUI", "m_showBriefingToggle"},
        {&IT_CHILDREN, "GUI::Item", "m_children"}, {&IT_NAME, "GUI::Item", "m_hashedName"},
        {&HS_HASH, "HashedString", "m_hash"},
        {&GL_HEAD, "LinkedList<GUI::Item>", "head"}, {&GL_NEXT, "LinkedList<GUI::Item>", "next"},
        {&GL_OWNER, "LinkedList<GUI::Item>", "owner"},
    };
    if (!(g_evaluate = api->ResolveSymbol("Scenario_Server::Evaluate"))) return fail("Scenario_Server::Evaluate");
    if (!(g_briefing = api->ResolveSymbol("GameGUI::UpdateScenarioBriefing"))) return fail("GameGUI::UpdateScenarioBriefing");
    if (!(g_gameServer = (BYTE **)api->ResolveSymbol("g_pGameServer"))) return fail("g_pGameServer");
    if (!(g_guiManager = (BYTE **)api->ResolveSymbol("g_pGUIManager"))) return fail("g_pGUIManager");
    if (!(g_humans = (BYTE *)api->ResolveSymbol("Human_Server::typeList"))) return fail("Human_Server::typeList");
    if (!(g_conditions = (const char **)api->ResolveSymbol("sScenario::szScenarioTypeConditions"))) return fail("szScenarioTypeConditions");
    for (size_t i = 0; i < sizeof fields / sizeof *fields; i++)
        if ((*fields[i].out = api->GetFieldOffset(fields[i].t, fields[i].f)) < 0) return fail(fields[i].f);
    if (api->GetEnumValue("eHumanType", "HUMAN_GOODGUY", &g_goodguy) != DK2ML_OK) return fail("HUMAN_GOODGUY");
    if (api->GetEnumValue("sScenario::eState", "STATE_COMPLETED_WIN", &g_win) != DK2ML_OK) return fail("STATE_COMPLETED_WIN");
    if (api->GetEnumValue("sScenario::eState", "STATE_INITIAL", &g_initial) != DK2ML_OK) return fail("STATE_INITIAL");
    if (api->GetEnumValue("GUI::Checkbox::eCheckboxState", "STATE_CHECKED", &g_checked) != DK2ML_OK) return fail("STATE_CHECKED");
    // optional extras
    if (!(PlayVoiceline = (fn_voice)api->ResolveSymbol("Human_Server::PlayVoiceline"))) api->Log("no man-down call (name not found)");
    if (!(CheckboxSetState = (fn_set_state)api->ResolveSymbol("GUI::Checkbox::SetState"))) api->Log("no objective tick (name not found)");
    g_renderer = (BYTE **)api->ResolveSymbol("g_pRenderer");
    ChangeText = (fn_change_text)api->ResolveSymbol("?ChangeText@StaticText@GUI@@QEAA_NPEBD@Z");
    if (!ChangeText) ChangeText = (fn_change_text)api->ResolveSymbol("GUI::StaticText::ChangeText");
    if (!ChangeText) api->Log("dash stays (GUI::StaticText::ChangeText not found)");
    CreateRenderFX = (fn_create_fx)api->ResolveSymbol("GameRenderer::CreateRenderFX");
    if (!CreateRenderFX && (CreateRenderFX = (fn_create_fx)find_pattern(PAT_CREATE_FX, sizeof PAT_CREATE_FX / sizeof *PAT_CREATE_FX)))
        api->Log("CreateRenderFX found by pattern");
    FX_TYPE = api->GetFieldOffset("RenderFX", "m_type");
    FX_STATE = api->GetFieldOffset("RenderFX", "m_state");
    FX_OWNER = api->GetFieldOffset("RenderFX", "m_ownerId");
    FX_TOTAL = api->GetFieldOffset("RenderFX", "m_totalLifetime");
    FX_RO = api->GetFieldOffset("RenderFX", "m_renderObject");
    FX_AFTERCC = api->GetFieldOffset("RenderFX", "m_afterColorCorrection");
    FX_TEXT = api->GetFieldOffset("RenderFX", "m_text");
    if (!g_renderer || !CreateRenderFX || FX_TYPE < 0 || FX_STATE < 0 || FX_OWNER < 0 || FX_TOTAL < 0 || FX_RO < 0 ||
        FX_AFTERCC < 0 || FX_TEXT < 0) {
        CreateRenderFX = NULL;
        api->Log("no secure countdown label (names not found)");
    }

    if (api->CreateSafeHook(g_evaluate, NULL, EvaluatePost, NULL) != DK2ML_OK || api->EnableHook(g_evaluate) != DK2ML_OK)
        return fail("hook on Evaluate");
    if (api->CreateSafeHook(g_briefing, BriefingPre, BriefingPost, NULL) != DK2ML_OK || api->EnableHook(g_briefing) != DK2ML_OK)
        return fail("hook on UpdateScenarioBriefing");
    api->Log("OK: fallen troopers must be secured (%.0f m, %d s) before a mission can be won", SECURE_RADIUS, SECURE_MS / 1000);
    return 0;
}
