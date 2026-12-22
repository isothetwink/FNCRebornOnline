# FNC Reborn Online

Play **Fight Night Champion** on Windows with a friend over LAN, Radmin VPN
or Tailscale. This fork of [FNC Reborn by Whompay](https://github.com/whompay/FNCReborn)
adds Head-to-Head, Online World Championship (OWC), local leaderboards,
Title Update 2 support and a setup program that includes this fork's source.

One player's PC hosts the online services. The **Xbox LIVE** menus connect
to that host without an Xbox Live account or EA server. Multiplayer is
experimental. Both players should use the same build.

[Install](#install) · [Play with a friend](#play-with-a-friend) ·
[World Championship](#world-championship) · [Troubleshooting](#troubleshooting)

Setup uses the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) to
recompile your Xbox 360 disc for Windows x86-64. You supply your own game,
title update and DLC. This repository includes no game files.

> FNC Reborn is a fan project. It is not affiliated with, endorsed by or
> sponsored by Electronic Arts, EA Sports or Microsoft.

## Status

Playable. The menus, Fight Now, Legacy mode, Champion mode, Create a Fighter
and saving and loading all work, with sound. The game runs at 60 FPS by default
(30, 120 and 144 are one setting away) and has its own **DISPLAY** tab in the
Settings screen for frame rate, VSync, resolution scale, anti-aliasing and
fullscreen. A camera behind your boxer is one button away (Back on the
controller). Older CPUs are covered: the build adapts to the CPU of the PC it is
built on.

### Known issues

- Fighters can occasionally disappear for a moment after skipping an in-fight
  cinematic.
- Some menu text flickers slightly.
- The short cutscene right after a fight shows nothing.
- Only the disc version this port was made with is supported. Setup warns if
  your `default.xex` is different.

## Install

You need Windows 10 or 11 (64-bit), a Direct3D 12 graphics card, your own
Fight Night Champion (Xbox 360) and about 15 GB of free disk space (16 GB of
RAM is recommended).

1. Get **FNCReborn-Setup.exe** from [this fork's releases](https://github.com/isothetwink/FNCRebornOnline/releases)
   when available. You can also download the setup artifact from a successful
   [Setup app build](https://github.com/isothetwink/FNCRebornOnline/actions/workflows/setup-app.yml)
   and extract the ZIP, or [build Setup yourself](installer/README.md).
2. Close the game, run Setup and choose your Xbox 360 `.iso` or the
   `default.xex` in your extracted game folder.
3. Choose an install folder, press **Install**, then **Play**. The first build
   takes about 15–60 minutes and downloads about 2.5 GB of tools. You don't
   need Visual Studio to install the game.

### Updating an existing install

If you have Setup 1.1.0, download Setup 1.1.1 or later once from
[this fork's releases](https://github.com/isothetwink/FNCRebornOnline/releases/latest)
when available. Close the game, open the new Setup and select your existing
folder. Use **Repair** to install the bundled version and refresh the shortcut.

After that, open **FNC Reborn Setup** and press **Update**. Setup checks
the latest stable GitHub release, verifies the download against GitHub's
SHA-256 digest, then opens the new Setup to finish the upgrade. Your folder,
selected packages, saves and settings carry over. **Repair** skips the
GitHub check and uses the bundled source. Missing build tools still need a
network connection.

In a development checkout, **Update** only downloads newer Setup versions
to `build/updates`. Use Git to update the source and **Build local** to
rebuild your checkout.

Use the **FNC Reborn Setup** shortcut to reopen Setup for optional content.

### Title Update 2 and DLC (optional)

Press **Add title update or DLC...** in Setup and select your own Xbox 360
package files, all at once if you like. Setup recognises each one. Keep the
DLC packages' original 42-character names.

- With Title Update 2 (for the US/EU disc), Setup also builds
  `dist\FNCReborn-TU2.exe`. The shortcuts and **Play** then start that one. It
  shares its saves and settings with `dist\FNCReborn.exe`.
- The game imports DLC when it starts.
- For LAN play, both players need the same version and matching DLC.
- **Bare Knuckles** (F1 → Extras) needs Title Update 2 and the Legends Pack. On
  a LAN, both players must set it the same before searching.

## Playing

Use the **FNC Reborn** shortcut. An Xbox controller works as on the console.

| Key / button | Effect |
|---|---|
| Back (View on newer controllers) or F2 | Switch between the TV camera and a camera behind your boxer |
| F1, or hold Start for a moment | Options menu |
| F11 | Fullscreen / window |

Saves are stored in `Documents\FNCReborn`.

### Options menu

Press **F1** or hold **Start** on the controller to open the options menu over
the game. Up/Down select, Left/Right change, A or Enter chooses, B or Esc
closes; the mouse works too. It has the display settings, the frame rate
counter, behind-the-boxer and first-person cameras, and LAN play. Changes are saved to
`dist\FNCReborn.toml` at once; the ones marked `*` take effect the next time
you start the game. A short press of Start still reaches the game as usual.

**Extras → Unlock All** lets you select local boxers, costumes and venues
without editing your progress. Leave and reopen the selection screen after
changing it. This setting does not install extra content.

## Play with a friend

1. Connect both PCs to the same LAN or VPN. Allow the game through Windows
   Firewall on the trusted network. Use matching versions and DLC.
2. Open **F1 → LAN Play** on both PCs and leave **LAN play** on. For a fixed
   host, set **EA server** to **This PC** on the host and **Another PC** on
   the other machine. Start the host first.
3. If discovery fails, enter the other player's LAN or VPN address under
   **Other PCs** on each PC. Check the address shown on each machine.
   If automatic selection picks the wrong adapter, enter **your own** VPN
   address in **Use address** and restart the game.
4. For a roster fight, both players choose **Xbox LIVE → Fight Now →
   Head-to-Head → Ranked Quick Match** and the same weight class. For created
   boxers, follow [World Championship](#world-championship) instead.
5. If searches never pair, compare **EA server in use**, Legends Pack
   availability and **F1 → Extras → Bare Knuckles**. Cancel and search again
   after changing settings. Use Head-to-Head for Legends Pack boxers.

### Hosting and records

**EA server** in the options menu sets which PC runs the stand-in:
**Automatic** (the default) uses one already running on your network and
otherwise runs it on this PC, so the first PC to go online runs it; **This PC**
always runs it here; **Another PC** only uses one found on your network or at
**Other PCs**. **EA server in use** shows the one this copy is using. The PC
that runs it keeps each player's EA settings in `FNCReborn_ea_users.txt` in
its game folder.

## World Championship

1. Open **Xbox LIVE → World Championship** on both copies.
2. Press **X** in the hub to create or select a boxer. Confirm **Continue**
   to use the separate, leveled version of the boxer for this mode.
3. Pick the same weight class on both copies and select **Fight** on each.
   Head-to-Head and World Championship have separate matchmaking queues.

The game stores the boxer locally. The LAN server stores the selected boxer
ID for each division and the online boxer data for each player. Keep the
same host and LAN identities across sessions. For two installs in sibling
directories, launch both with `--fnc_lan_shared_profiles=true` to keep
`FNCReborn_ea_users.txt` in their common parent regardless of who hosts.
Keep the two local save directories separate.

**F1 → LAN Play → OWC records** shows wins, losses, draws and KOs on the
server PC or a copy sharing its records file. Click the row or use left
and right to cycle players. Reopen F1 to refresh. Records belong to each
LAN player and division, even after replacing a boxer. The first decisive
winner becomes the LAN champion. A challenger takes that title by beating
the champion. Throwing in the towel counts as a loss.

**Fight Now → Leaderboards** shows these LAN records in the game's own table:
Head-to-Head, then World Championship by division (Heavyweight, Light
Heavyweight, Middleweight). Each board lists rank, boxer, wins, losses, draws,
points (3 a win, 1 a draw) and KOs, highest wins first. Head-to-Head records
are kept by the stand-in from every finished two-player Head-to-Head fight.

This is a local record book. The game's original hub can still show 0–0,
boxer level 0/99 and no world rank. Monthly awards and EA belts are
unavailable. Both created boxers have appeared in
a live bout. A face rendered black in one test and another run crashed
during the intro. A full ten-round decision has not been verified.

### XP and stat editor

The LAN server awards 500 XP for winning, 600 total for a KO, 300 for a
draw and 150 for a completed loss. Throwing in the towel awards the
opponent 500 and gives the forfeiting player zero. Return to the OWC hub to synchronize. Spend XP under **My Boxer →
Boxer Growth**. Select **Apply changes and continue** to keep purchases.

Open **F1 → LAN Play → OWC stat editor** at the OWC hub. Choose the
division and use left/right or click a row to adjust it. Available XP
moves in steps of 1,000. **Add 100,000 XP** and **Max all skills** are
shortcuts. Choose **Apply changes** to save. Reopen Boxer Growth to see
the updated values. Direct skill edits cost no XP. The normal skill budget
is 220. Maxing all 17 skills sets 340 levels and can prevent additional
normal purchases. Use the editor to lower levels again.

Keep the local `FNCReborn_owc_<player ID>.txt` with your LAN identity
and game saves. It tracks the balance, last credited total and skills
per division. The host file keeps lifetime earnings. Use matching builds
on both players and keep the same server across sessions.

**Athleticism boosts** lets you choose Game Default, None, Bronze (+2),
Silver (+4) or Gold (+6) for strength, speed, endurance, conditioning,
toughness and reflexes. **Equip all gold** sets all six at once.
**Max athleticism** sets each rating to 100, so turn it off to see boost
gains. Select **Apply changes** and reopen Boxer Growth. For the original
ratings, turn Max off, select **Use game defaults** and apply.

## Troubleshooting

| Symptom | What to check |
|---|---|
| Setup stops | Check `build\setup.log`, fix the reported problem and retry. Setup skips completed steps. |
| The host is missing | Check **Other PCs** and **Use address**. The default discovery port is UDP 14350. The host also uses TCP 14350. |
| The fight won't connect | Check UDP 1000 and 3659 between players on the LAN or VPN. |
| The game hangs | Create an empty file named `dump_stacks` without an extension beside the running executable. The game writes `FNCReborn_stacks.txt` and removes the trigger file. |

**Testing status.** Two copies on one PC have reached Round 1 in
Head-to-Head and a live OWC bout. Use separate save folders. The second
copy uses separate ports, including UDP 3660 for the tunnel. Only the
foreground copy takes controller input. A full remote match and the
latest rematch fix for the host leaving first still need confirmation.

## Configuration

Most settings are in the game's Settings screen under **DISPLAY**. Everything
is also in `dist\FNCReborn.toml` (Setup creates it once and never overwrites
it). The useful ones:

| Setting | Effect |
|---|---|
| `fnc_frame_rate` | Frame rate cap: `30` (original), `60` (default), `120` or `144` |
| `vsync` | `true` or `false` |
| `resolution_scale` | Internal resolution: `1` (720p) or `2` (1440p) |
| `fullscreen` | Start in fullscreen (`true`) or a window (`false`) |
| `texture_cache_memory_limit_soft` / `_hard` | Texture memory in MB. Lower to `1024` / `2048` on a GPU with 4 GB or less |
| `fnc_tp_back`, `fnc_tp_height`, `fnc_tp_side`, `fnc_tp_fov` | Position and zoom of the camera behind your boxer |
| `fnc_tp_smooth` | How smoothly that camera follows (`0` rigid to `0.95` very floaty) |
| `fnc_view_boxer` | Set to `1` if that camera follows your opponent instead of you |
| `fnc_view_first_person` | `true` turns that camera into a first-person view |
| `fnc_show_fps` | Frame rate counter in the top-left corner |
| `fnc_unlock_all` | Unlock boxers, costumes and venues in selection menus (off by default) |
| `fnc_bare_knuckles` | Bare Knuckles for TU2 with the Legends Pack |
| `fnc_lan_play` | LAN play through the Xbox LIVE menus (`true` by default) |
| `fnc_lan_name` | Your name for other LAN players (empty: your profile's name) |
| `fnc_lan_peers` | Extra addresses to look for games at, comma separated |
| `fnc_lan_address` | This PC's address to give out (empty: picked automatically) |
| `fnc_lan_discovery_port` | Port used to find games (UDP) and to reach the EA stand-in (TCP) (`14350`) |
| `fnc_lan_ea_server` | Which PC runs the stand-in for EA's online service: `auto` (default), `this_pc` or `other_pc` |

## How it works

The ReXGlue SDK translates every PowerPC function in the game's executable to
C++ and reimplements the Xbox 360 kernel, GPU (on Direct3D 12), audio and
input. This repository adds the Fight Night Champion-specific parts:

| Path | Contents |
|---|---|
| `config/fnc_manifest.toml` | Recompiler configuration: functions static analysis misses |
| `config/FNCReborn.toml` | Default settings |
| `project/src/fnc_hooks.cpp` | Frame rate unlock |
| `project/src/player_camera.cpp` | The camera behind your boxer |
| `project/src/fnc_settings_menu.cpp` | Values for the DISPLAY tab |
| `project/src/fnc_fps_overlay.cpp` | Frame rate counter, F11 fullscreen |
| `project/src/fnc_menu.cpp` | Options menu (F1 / hold Start) |
| `project/src/fnc_lan.cpp` | LAN play: Xbox LIVE sessions, addresses and QoS over the local network |
| `project/src/fnc_blaze.cpp` | LAN play: a stand-in for EA's online service (Blaze), run by one PC for the network (in progress) |
| `project/src/fnc_dlc.h` | Local Marketplace package import |
| `project/src/fnc_bare_knuckles.inl` | TU2 Bare Knuckles mode |
| `project/src/fnc_config.cpp` | Saving settings to `FNCReborn.toml` |
| `project/src/fnc_sampler.cpp` | Crash reports and an optional profiler |
| `patches/rexglue-sdk.patch` | Changes to the SDK that the game needs |
| `installer` | The source of FNCReborn-Setup.exe, which also builds the Title Update 2 version |
| `tools/xiso_extract` | Xbox disc image (XDVDFS) extractor |
| `tools/display_tab` | Python version of Setup's DISPLAY tab step, for development |

[docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md) explains the individual fixes.

## Contributing

Bug reports and fixes are welcome. See [CONTRIBUTING.md](CONTRIBUTING.md).

## Legal

This project distributes only original source code, configuration files and a
patch to the BSD-licensed ReXGlue SDK. It does not include, and must not be
used to distribute, any part of Fight Night Champion: no disc images, game
files, recompiled code or built executables. Dump your own disc. Requests for
or links to game files will be removed.

The project's own code is released under the [Apache License 2.0](LICENSE).
If you share, re-upload or build on it, you must keep the [NOTICE](NOTICE) file
and credit it as **FNC Reborn by Whompay**. The SDK and the libraries it
downloads during the build are covered by their own licenses; see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). "Fight Night" and "Fight
Night Champion" are trademarks of their owner and are used here only to name
the game this project works with.

## Credits

- **FNC Reborn by Whompay**: the project itself.
- [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) by Tom Clay and
  contributors.
- [Xenia](https://xenia.jp) by Ben Vanik and contributors, which the SDK is
  derived from.
- illusion, for the Fight Night Champion "Unlock FPS" patch in
  [xenia-canary/game-patches](https://github.com/xenia-canary/game-patches),
  which pointed to the game's frame timer.
- EA Canada, for the game.
