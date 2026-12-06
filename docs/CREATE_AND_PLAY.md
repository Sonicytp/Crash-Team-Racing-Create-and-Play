# Crash Team Racing Create and Play

Create and Play is a version of the OCTR Nitro-Fueled PC port built around sharing mods. Players
browse, install or play custom content straight from the game. That covers characters, tracks, kart
pieces, skins, HUDs and audio. They upload their own mods from their mods folder, and they see other
players' custom characters in online lobbies, VRChat style.

It builds on the port's existing mod loader. Mods are still mounted at startup with the same
checks, and the racer merger still lets several character mods coexist. Create and Play adds a
cloud of content around it.

## What's where

| Piece | File | Runs where |
|---|---|---|
| Content hub (the "cloud") | `server/cnp_hub.py` | Any PC or server; Python 3.9+, standard library only |
| Mod classifier | `scripts/cnp_classify.py` | Player's PC, and on the hub for every upload |
| Client: browse, install, play, upload, lobby cache | `scripts/cnp_client.py` | Player's PC (run by the game and the launcher) |
| Launch integration | `scripts/cnp_launch.py`, `run.py` | Player's PC |
| Custom Content screen | `gpu/shim/cnp_content.cpp` | In the game (overlay) |
| Lobby racer fallbacks | `src/runtime_cnp.c`, `src/runtime_online_mode.c` | In the game (runtime) |
| Main menu entry | `gpu/shim/bbport_graphics_tab.cpp` (hook), `tools/cnp_menu_probe.py` | In the game |
| Branding | `art/cnp-icon.png`, `art/cnp-logo.png`, `packaging/windows/icons/ctr.ico` | |

## Running a hub

```bat
python server\cnp_hub.py --host 0.0.0.0 --port 8095 --name "My Create and Play Hub" --admin-token <secret>
```

The hub keeps everything in `hub-data\` (a SQLite file plus the uploaded ZIPs). For a public hub,
put it behind HTTPS (Caddy or nginx) and give players the `https://` address. Players set the
address in **Custom Content > Settings**. The default is `http://127.0.0.1:8095`, a hub on the same
PC, which is handy for testing.

Options:

- `--invite CODE`: only people with the code can make accounts.
- `--max-upload-mb N`: the largest package, 1024 MB by default. Tracks are the big ones (60–400 MB).
- `--allow-code`: also accept packages with executable patches (`.xml`). **Off by default.** In this
  port the game's code runs natively on the CPU, so a patch is native code on every player's PC. A
  public hub should leave it off. If you turn it on, the game shows a warning and asks before
  installing such content, and that content is never streamed from the cloud or fetched in lobbies.

Every upload is checked before anyone can see it:

- It must be a ZIP of game assets only (`.pak`, `.igz`, `.lng`, `.bk2`, sounds, manifests,
  readme/pictures). Programs, links, encrypted entries and paths outside the package are refused.
- It's classified again on the hub with the same rules the game uses, so a "Character" really
  adds a racer.
- A racer's internal name (`DriverDonald`) belongs to the first account that publishes it. The
  game identifies other players' racers only by that name, so one name always means one item.
  Re-uploads by the owner become new versions.

## In the game

### Custom Content screen

Open it from the main menu's **Custom Content** entry below Pit Stop (see "Main menu entry" for its
status), or from the overlay: **Insert** or **L3+R3**, then **Custom Content > Open Custom Content**.

- **Tabs** by category: All, Characters, Tracks, Kart Pieces, Skins, HUD & Menus, Audio, Other
  (plus Code Patches when the hub allows them). There's also a search box and a sort order
  (Newest, Most downloaded, A–Z).
- **Cards** with the picture, name, creator, category label, size, downloads and the racer's
  fallback.
  - **Install**: kept until you uninstall it.
  - **Play**: from the cloud. Kept while you use it, removed first when the cloud cache is full.
  - **Keep it**: turns cloud or lobby content into an install.
  - **Update**: shown when the hub has a newer version.
  - **Uninstall**
- New content mounts when the game starts. Opened from the main menu, the screen says **Back + add content**
  once something changed: leaving it restarts the game with the new content, skips the logo videos and
  presses through the legal and title screens, and comes back on the main menu
  (`src/runtime_quick_start.c`). From the Insert menu, which can be open in a race, it offers **Restart now**.

### Upload Content (top right)

1. The first time, make an account: pick a name. The key is saved as `cnp_account.json` beside
   `bbport.ini`, and you should never share it, just like `ryunet_online.key`.
2. The left list shows every mod in your mods folder, each labelled with what it is: **Character,
   Track, Kart Piece** (or **Kart Body / Wheels / Decal / Paint / Sticker** for a single part),
   **Skin, HUD & Menus, Audio, Code Patch, Other**. It also warns about problems. One example:
   two track mods both replacing `update3.pak` can't be on together.
3. Pick one, then set its name, category, description and an optional PNG picture. Characters and
   skins also get a **fallback racer**: who other players see when they don't have yours yet, or
   when they hide custom racers in public lobbies.
4. Press **Upload**. Uploading again from the same mod publishes a new version.

How categories are detected (`scripts/cnp_classify.py`, checked against the game's own archives):

| Category | Detected from |
|---|---|
| Character | `driver<name>.pak` for a racer the game doesn't have (with the racer registration every racer mod ships) |
| Skin | outfits/skins of a racer the game has (`driver<stock>_outfit_*.pak`, `outfits/`, `actors_stripped/Drivers/`) |
| Track | a `track.json` package, or a level archive `t<NNN>_*.pak` / `a<NNN>_*.pak` that isn't one of the game's, or level registration |
| Kart Piece | `kart<name>.pak` (body), `kartcustomization_wheels_*.pak`, `*_decals.pak`, `colorschemes.pak` (paint), `stickers.pak`, or those paths inside any archive |
| HUD & Menus | `ui/`, `vsc/ui/`, GuiStandard textures, fonts |
| Audio | sounds only |
| Code Patch | executable patches only |

### Settings

- Hub address.
- **Public lobbies**: *Show everyone's custom characters* (the default), or *Show custom characters
  as their fallback racer*.
- **Fallback for unknown racers**: Crash by default, or any of the game's racers.
- **Download characters I meet in lobbies**, and the **cloud cache** size.

## Online lobbies: seeing everyone's custom characters

The lobby's customization message names each player's racer (`DriverDonald`), and the game loads it
from `archives/driverdonald.pak`. Before Create and Play, a racer you didn't have showed as Crash.
Now `src/runtime_cnp.c` decides:

| The other player's racer | Private lobby | Public lobby, "show" | Public lobby, "fallback" |
|---|---|---|---|
| One of the game's own | itself | itself | itself |
| Custom, and you have it (installed, played or cached) | itself | itself | **its fallback** |
| Custom, and you don't have it | **its fallback**, then fetched | **its fallback**, then fetched | **its fallback** |

"Its fallback" is the racer the uploader chose on the hub. If the hub doesn't know the racer, it's
your own fallback setting (Crash by default).

**The lobby cache (VRChat style).** When the game meets a racer it can't show, it writes the name to
`cnp_lobby_missed.txt`. It also writes the room's players to `cnp_lobby_roster.txt`. While the game
runs, `cnp_client.py lobby --watch` reads both. It looks racers up on the hub, and it reads the
other players' loadouts (each player's launcher publishes the lobby-safe content they have
installed). It then downloads that content into the cloud cache. **From your next session, you see
those players' custom characters.** Only racers and skins are fetched this way, never tracks,
never kart pieces, never anything with code. The cache is limited in size and least recently used
content goes first.

Why "next session" and not instantly? The game registers racers only at startup
(`looseData/systemData.igz`, `characterlisting.igz`, merged by `scripts/racer_registry.py`). Loading
a new racer into a running game would mean rebuilding those structures in memory. That's possible
future work, but it needs testing against the real game.

Kart pieces in lobbies: the customization message's kart fields haven't been mapped yet, so other
players' custom kart pieces show only when you have them.

## Files beside `bbport.ini`

| File | What |
|---|---|
| `cnp.json` | Create and Play settings |
| `cnp_account.json` | your hub account key: **never share it** |
| `cnp_fallbacks.txt` | `racer=fallback` lines the game reads |
| `cnp_lobby_missed.txt`, `cnp_lobby_roster.txt` | written by the game, read by the lobby cache |
| `cnp-cache/` | pictures and downloads in progress |
| `mod-state/cnp-content.json` | what came from the hub, and how (installed / cloud / lobby) |
| `mod-state/cnp-uploads.json` | which of your mods you've uploaded |

Downloads go into the mods folder as `<Name> [cnp-<id>].zip` and are switched on in `patches.json`,
so the launcher's Mods page lists them as well. Uninstalling removes only files the client
downloaded itself, checked by SHA-256. Your own files are never touched.

## Main menu entry

The port already added a native **Quit Game** button to the main menu. It repurposed a
Switch-only button and pointed its "open level" at a map that doesn't exist, and the port's
`loadMap2_VSC` hook turns that map into quitting. Custom Content uses the same mechanism: a button
whose level is `Octane/Octane_CnpContent0/Octane_CnpContent0` opens the Custom Content screen. The
hook is in `gpu/shim/bbport_graphics_tab.cpp`.

What's left is the button itself: a copy of Pit Stop's button, placed below it, relabelled and
linked into the menu's up/down navigation. `ui/Octane_MainMenu.igz` is inside the 1.21 update
archives (`update.pak`, `update2.pak`), so writing that patch needs the file. Run:

```bat
python tools\cnp_menu_probe.py "E:\Crash Team Racing Nitro Fueled [ patch 60fps ]\CUSA13795-1.21-merged" --out cnp-menu-probe
```

That writes the menu's files and a `report.txt` listing every button's object, position and
navigation links. From that report the patch can be written like `show_quit` in
`scripts/graphics_tab.py`. Until then, the overlay opens the screen.

## Testing

```sh
python -m pytest tests/test_cnp_classify.py tests/test_cnp_hub.py tests/test_cnp_client.py
cc -std=c11 -Wall -Wextra -Werror -pthread -Isrc tests/test_cnp.c src/runtime_cnp.c -o out/cnp-test && out/cnp-test
```

Checked so far:

- **Classifier, hub and client tests** pass. They cover upload, browse, install, play, cache
  eviction, uninstall, lobby fetch, roster prefetch, racer-name claims, unsafe-package refusal and
  settings.
- **Real mods.** Donald Duck (a character) and Daisy Cruiser MK8 (a track) were uploaded,
  downloaded by a second player, and accepted by the port's own mod loader (`mod_library.scan`)
  with no messages.
- **Lobby fallback logic** has a C unit test, built with clang and gcc.
- **`cnp_content.cpp`** compiles cleanly for Linux and against the MinGW-w64 Windows headers.

Tried in the real game (Windows, MSYS2 CLANG64 build): the screen and its controller navigation, the main
menu entry with the plus icon, install and upload against a local hub, and the reload after new content.

Still to test in the real game:

- The quick start's press on the title screen (matched by name since 04/12).
- The public-lobby fallback.
- The lobby cache across two PCs.
- `run.sh` (Linux) doesn't call `cnp_launch.py` yet.
