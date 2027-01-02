# Virtual Jaguar U

An Atari Jaguar emulator for the **Nintendo Wii U**. It is a standalone app for consoles running [Aroma](https://github.com/wiiu-env/Aroma), with menus made for the TV and the GamePad and a recompiler written for the Wii U's PowerPC processor. RetroArch is not needed.

It is a fork of [libretro/virtualjaguar-libretro](https://github.com/libretro/virtualjaguar-libretro), which does the emulation. The Wii U work is on the [`wiiu-port`](../../tree/wiiu-port) branch.

> **Status:** in development. Several games are playable, and the next step is performance. See [Performance](#performance).

## Target platform

| | |
| --- | --- |
| Console | Nintendo Wii U |
| Environment | Aroma (Tiramisu is not tested) |
| Formats | `.wuhb` (recommended) and `.rpx` |
| Controllers | Wii U GamePad, Wii U Pro Controller |
| Screens | TV, GamePad, or both |

## Features

**Speed**
- Recompiler (JIT) that turns the Jaguar's GPU and DSP code into PowerPC code
- Picture drawn on a second CPU core
- Faster paths for common blitter work
- Upscaling done by the Wii U's GPU

**Screens and picture**
- TV only, GamePad only, or TV + GamePad
- On-screen number pad on the GamePad in TV + GamePad mode, with keys that light up when touched
- 2x and 3x upscaling (up to 2x in GamePad mode), 16:9 stretch and a smooth filter
- CRT filters, flat or curved, with scanlines and blur
- Frameskip: off, 1, 2 or automatic

**Controls**
- Atari Jaguar PowerPad or Pro Controller, selectable during a game
- Every button can be rebound, separately for each of the two
- Touch control in all menus

**Menus**
- Game list with box art, descriptions, genre and release date
- Settings for the emulator, audio / video and controls, also available during a game
- Game folder browser

**Files**
- No BIOS files needed
- Saves are written to a new file before the old one is replaced
- Detailed logs for finding problems and slow spots

## Installing

1. Open the newest successful run of the [Wii U build](../../actions/workflows/wiiu.yml) and download `virtualjaguar-wiiu` at the bottom of its page. GitHub asks you to be signed in for this.
2. Unzip it and copy `virtualjaguar_wiiu.wuhb` to `SD/wiiu/apps/`.
3. Put your games in `SD/roms/jaguar/`. The app makes this folder if it is missing, and another one can be picked in the settings.
4. Start Virtual Jaguar from the Wii U Menu.

Cartridge games can be `.j64`, `.jag`, `.rom`, `.abs`, `.cof`, `.bin` or `.prg`. Jaguar CD images (`.cue`, `.cdi`, `.chd`) show up in the list, but have not been tested on the Wii U.

No games are included. Use copies of games you own.

### Folders on the SD card

| Folder or file | What it holds |
| --- | --- |
| `virtualjaguar/` | Game saves (`.srm`) |
| `virtualjaguar/settings.ini` | Settings |
| `virtualjaguar/covers/` | Box art, downloaded or your own. Name a `.png` or `.jpg` after the game's file |
| `virtualjaguar/Logs/` | Logs |
| `virtualjaguar/Cache/` | Results of the startup tests |

## Default controls

| Wii U | PowerPad |
| --- | --- |
| D-Pad or left stick | D-Pad |
| A / B / X | A / B / C |
| + / − | Option / Pause |
| L / R | 4 / 6 |
| ZL / Y / ZR | 7 / 8 / 9 |
| HOME | Opens the pause menu |

The other number keys have no button until you bind one. In TV + GamePad mode they are all on the number pad.

If the screen stays black because of the chosen display mode, hold any button while the app starts to get the display options back.

## Performance

Measured on a Wii U with v0.9.0:

| Game | FPS in gameplay |
| --- | --- |
| Rayman | about 60 |
| Super Burnout | mostly 55–60 |
| Atari Karts | 40–42 |
| Alien vs Predator | mostly 50–60 (frame skip on) |
| Doom | mostly 35–50 (frame skip on) |

## Building

With devkitPro's `wiiu-dev`, `wiiu-sdl2` and `wiiu-sdl2_ttf` packages:

```sh
make -j"$(nproc)" platform=wiiu
"$DEVKITPRO/portlibs/wiiu/bin/powerpc-eabi-cmake" -S wiiu -B build-wiiu -DCMAKE_BUILD_TYPE=Release
cmake --build build-wiiu -j"$(nproc)"
```

GitHub Actions does the same on each push to `wiiu-port`. The app is in [`wiiu/`](wiiu), and the recompiler is [`src/core/risc_jit_ppc.c`](src/core/risc_jit_ppc.c).

## Reporting problems

Report Wii U problems here, not to libretro. Attach the log from `SD/virtualjaguar/Logs/`, and say which game it was and what happened.

For the RetroArch core and the desktop app, see [the original project](https://github.com/libretro/virtualjaguar-libretro).

## Credits and license

- Wii U port: [bruhster8443](https://github.com/bruhster8443), with code written by Claude.
- Original Virtual Jaguar by David Raingeard (Potato Emulation).
- SDL/Linux/Win32 port by Niels Wagenaar and Carwin Jones (SDLEMU).
- Cleanups, the Qt GUI and upstream maintenance by James Hammons (Shamus).
- libretro port by the libretro/RetroArch [contributors](https://github.com/libretro/virtualjaguar-libretro/graphs/contributors), maintained by Joseph Mattiello ([@JoeMatt](https://github.com/JoeMatt)).
- Box art from [libretro-thumbnails](https://github.com/libretro-thumbnails/Atari_-_Jaguar).
- Press Start 2P font by CodeMan38, under the [Open Font License](wiiu/assets/PressStart2P-OFL.txt).

Licensed under the [GNU General Public License v3.0](LICENSE). Not affiliated with Atari or Nintendo.
