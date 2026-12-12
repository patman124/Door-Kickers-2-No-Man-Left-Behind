# Door Kickers 2: No Man Left Behind (Modloader version)

> This mod is a plugin for the [Door Kickers 2 Modloader](https://github.com/gabrweu/doorkickers-modloader) (dk2ml). There is no standalone version.

In stock Door Kickers 2, a mission ends the moment its objectives are done, even with troopers lying KIA or incapacitated on the floor.

With this mod, you don't leave anyone behind. When the objectives are done but a trooper is down, the mission keeps going until every fallen trooper has been secured for medevac.

## How it plays

- When the objectives are done and someone is down, the mission doesn't end. A trooper calls "man down" and the objectives panel opens for a few seconds:
  - ☑ Objectives complete
  - Retrieve fallen comrades (0/2)
- To secure a fallen trooper, keep any standing trooper within 2 m of them for 10 seconds. A "Securing 10s" countdown appears on the body. If everyone steps away, the countdown resets.
- Each secured trooper updates the count. Once the last one is secured, the mission ends as normal.
- If you play with a mod that can revive incapacitated troopers, such as the medkit in the Blue Vector mod, a revived trooper is back on their feet and no longer needs securing.

KIA and incapacitated troopers both count. The secure countdown only runs while the game is unpaused.

How you lose is unchanged. Missions where nobody goes down play exactly as before. The new objective and countdown text is in English in every game language.

## Install

1. Install the [Door Kickers 2 Modloader](https://github.com/gabrweu/doorkickers-modloader) (see its install steps).
2. Subscribe to No Man Left Behind on the Steam Workshop and enable it in the game's Mods menu.
3. Quit the game and start it again through Steam. Code mods only load on a full game start. The modloader asks for permission before it runs a Workshop mod's code: choose Continue.

Without the Workshop, copy `no_man_left_behind.dll` from the GitHub release into the `mods_native` folder in the game folder (create it if it doesn't exist) instead of step 2.

On Linux / Steam Deck (Proton), the modloader needs this launch option (Steam → right-click Door Kickers 2 → Properties → Launch Options):
```
WINEDLLOVERRIDES="dbghelp=n,b" %command%
```

### Check that it's working

`dk2ml.log` in the game folder should contain a line from `no_man_left_behind.dll` starting with `OK:`. During a mission it also logs troopers going down, the mission being held, and each trooper secured.

## Works with

- **[Charlie Mike - Package Not Secured](https://github.com/patman124/Door-Kickers-2-Charlie-Mike-Package-Not-Secured):** both mods can be used together, in any load order. In Hostage Rescue, Abduction and VIP missions this mod first waits for Charlie Mike's objective (hostages escorted, HVT or VIP extracted), then holds the mission until the fallen are secured. It asks Charlie Mike through its modloader interface; without Charlie Mike it works on its own.
- **Blue Vector (separate mod):** revives with its medkit are detected.

## Game updates

The plugin finds almost everything it uses by name in the `DoorKickers2.pdb` the game ships with, so it usually keeps working after an update. If an update removes a name it needs, the plugin switches itself off: you get stock rules, and `dk2ml.log` says which name is missing. The countdown label and the "man down" call are optional: if their parts can't be found, they're skipped and the rest still works.

## Co-op

Only the host's game decides when a mission ends, so the host needs the mod.

## How it works

The game decides whether a mission is won or lost in `Scenario_Server::Evaluate`. The plugin puts a modloader safe hook after it, and while any fallen trooper hasn't been secured, it changes a win into "mission continues". The game's code itself is never patched.

- **Fallen troopers:** found from the game's list of humans. A trooper is down when their health is 0 or below (incapacitated is exactly -10000).
- **Objective text:** the plugin points the mission type's objective-text entry at its own text while the mission is held, and puts the original back afterwards.
- **Panel pop:** a hook on `GameGUI::UpdateScenarioBriefing` makes the panel act as if the mouse were over its info button.
- **Countdown:** one of the game's own world-text effects (a `RenderFX` of type text).

## Building from source

With [Zig](https://ziglang.org/) (also available through `pip install ziglang`):

```
zig cc -target x86_64-windows-gnu -shared -O2 -s -o no_man_left_behind.dll no_man_left_behind_plugin.c
```

or with MinGW-w64:

```
x86_64-w64-mingw32-gcc -shared -O2 -s -o no_man_left_behind.dll no_man_left_behind_plugin.c
```

Put the DLL in a `native` folder inside the mod folder (`<mod>\native\no_man_left_behind.dll`), or in the game's `mods_native` folder.

`dk2ml/dk2ml.h` is the modloader's plugin API header, copied unchanged from the modloader (MIT, see `dk2ml/LICENSE`).

## License

MIT, see [LICENSE](LICENSE). The `dk2ml/` folder holds the modloader's plugin header, under its own license.
