# Project Dark Moon

Project Dark Moon is an unofficial native Windows port of the Nintendo 3DS game *Luigi's Mansion 2*, known in America
as *Luigi's Mansion: Dark Moon*. It plays the European or the American version from a dump of your own cartridge.

The program contains no game files and no part of the game's code. On the first start, it imports the game from your
dump and compiles the game's code on your PC.

> **For rights holders:** Project Dark Moon is a non-commercial fan project and is not affiliated with or endorsed by
> Nintendo or Next Level Games. If Nintendo asks for the project to be discontinued or taken down, we will comply
> immediately. Please open an issue or contact the repository owner on GitHub.

<p align="center">
  <img src="docs/screenshots/front-garden.png" width="800"
       alt="The Project Dark Moon window with its title bar and menu bar: Luigi with his flashlight at the start of the front garden of the Gloomy Manor on the large top screen, the map of the front garden on the small bottom screen in the bottom right corner">
</p>

<p align="center"><em>Luigi's first steps in the front garden: the top screen large, the bottom screen with the map
small in the corner.</em></p>

| First start: the game's code is compiled on your PC | Config > Screen Layout, one of the Config windows |
| --- | --- |
| <img src="docs/screenshots/preparing-the-game.png" width="400" alt="The Preparing the Game window: Compiling the Rom (30 of 54), with the time so far"> | <img src="docs/screenshots/screen-layout-config.png" width="400" alt="The Screen Layout Config window with the layout, the screen gap and the small screen's position, size and frame"> |

## Current state

Project Dark Moon 1.0.0 runs the European and American versions from the title screen through the opening into the
first gameplay scene, with sound and at 60 frames per second. The first two missions of the European version have been
played by hand. Saving and loading work. [docs/STATUS.md](docs/STATUS.md) lists what was tested and the known problems.
If the game stops or looks wrong, please open an issue and attach `userdata\projectdarkmoon.log` from that run; the next
start overwrites it.

## What you need

- Windows 10 or 11, 64-bit
- A graphics card with Direct3D 11 (feature level 10_0 or newer). Without one, the program draws in software, which
  is much slower.
- 4 GB of memory
- About 1.5 GB of free disk space
- A decrypted dump of your own cartridge

No internet connection is needed.

### Which dump works

| Dump | Works? |
| --- | --- |
| Decrypted `.3ds` / `.cci` | **Yes** |
| Encrypted `.3ds` / `.cci` | No, only decrypted dumps |
| `.cia` files, eShop downloads, images that need a seed | No |
| Other games | No |

Trimmed dumps work too.

**Project Dark Moon does not include or link to the game, and the game is not available from this project.**

## Setting up

1. Unpack `ProjectDarkMoon-1.0.0-windows-x64.zip` into a folder you can write to, such as `C:\Games`, but not into
   `Program Files`.
2. Put your dump next to `ProjectDarkMoon.exe`, or open it later with **File > Open Cartridge Image** or by dragging
   it onto the window.
3. Start `ProjectDarkMoon.exe`. If Windows says it protected your PC, choose **More info > Run anyway**.
4. The first start imports the game, and then **Preparing the Game** compiles its code. This takes about a minute on a
   fast PC and a few minutes on a slow one, once for each version of the game and again after some updates of
   Project Dark Moon. Later starts go straight into the game.

Saves, settings and everything else the program writes stay in the `userdata` folder beside it;
**File > Open User Data Folder** opens that folder.

## Playing

**View > Screen Layout** shows the two screens stacked, side by side, as a large top screen with the bottom screen
small in a corner, in two windows or one at a time; **Tab** swaps them. The **View** menu also has fullscreen
(**F11** or **Alt+Enter**), the small screen's place and size, the picture's shape and smoothing, the window size and
the internal resolution, up to 6x that of the 3DS. **Config** opens windows for Video, Screen Layout, Sound and
Controls.

Click the bottom screen to touch it. Xbox-style gamepads work too, and the keys can be changed in
**Config > Controls** (**Help > Keyboard Layout** lists them). Hold **C** to fast-forward at up to twice the speed;
**F12** saves a screenshot. The game's text follows the language of Windows, or is in English where the game does
not have that language.

**Game > 60 FPS** (on by default) fixes a bug in the game's frame limiter: the game draws about 120 frames a second
but shows only half of them, unevenly. With the fix it draws 60 even frames a second with half the work.

## How the port works

Project Dark Moon is written from scratch in C++; only the time stretching of the sound in fast forward follows the
SoundTouch library. It works by static recompilation: its recompiler translates the game's ARM11 code into C++, and the
[llvm-mingw](https://github.com/mstorsjo/llvm-mingw) compiler builds that into a DLL on your PC. The program loads the
DLL when the game starts, and an interpreter runs any code the recompiler did not find. Around the game's code, the
program stands in for the rest of the 3DS: a small kernel with the system services the game uses, the PICA200 graphics
chip (drawn with Direct3D 11 or in software) and a mixer in place of the sound processor's firmware.

## Building from source

Building needs llvm-mingw, CMake and Ninja on the `PATH`:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

With these tools unpacked into `_toolchain/`, `tools/build.sh` runs the same steps; it needs a POSIX shell such as
Git Bash. `tools/package.ps1` makes the release archive, and `build/gmrun.exe` runs the game without a window
for automated tests (`gmrun --help` lists its options).

## Legal

- Project Dark Moon's own code is under the [MIT License](LICENSE). It grants no rights to the game or to any other
  game content.
- `src/shell/stretch.h`, the time stretching of the sound in fast forward, follows TDStretch of the SoundTouch library
  by Olli Parviainen and is under the GNU Lesser General Public License 2.1 or later; see
  [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt).
- `ProjectDarkMoon.exe` also contains runtime libraries of the compiler it is built with: the mingw-w64 runtime, and
  libc++, libc++abi, libunwind and the compiler-rt builtins from LLVM. Their licences and notices are in
  [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt), which lies next to `ProjectDarkMoon.exe` in the release
  archive.
- The `toolchain` folder in `ProjectDarkMoon-1.0.0-windows-x64.zip` is the part of llvm-mingw 20261020 that compiling
  the game's code needs (Clang, LLD, libc++, libunwind, compiler-rt and the mingw-w64 headers and runtime). Their
  licences are in `toolchain\LICENSE.TXT`, `toolchain\x86_64-w64-mingw32\share\mingw32\` and
  `toolchain\LICENSE.llvm-mingw-wrapper.txt`.
- `ProjectDarkMoon.exe` holds no part of the game's code. The 60 FPS switch recognises the game's frame limiter by a
  SHA-256 checksum and puts two instructions of its own in place of two of the game's.
- *Luigi's Mansion*, *Nintendo 3DS* and *Nintendo* are trademarks of Nintendo. All game content belongs to its
  owners.
- Never add game files, cartridge images, console keys or anything extracted or compiled from them, including the
  compiled game code in `userdata\recomp` and the translated shaders in `userdata\shadercache`, to this repository,
  its issues or its releases. Please buy the game.
