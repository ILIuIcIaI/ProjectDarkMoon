# Status

What has really been run while making version 1.0.0, on Windows 11 with the European (`CTR-P-AGGP`) and the American (`CTR-P-AGGE`) cartridge image, on
one fast PC (Intel Core i7-14700F with 28 logical processors, 32 GB of memory, GeForce RTX 5070 Ti). The weaker tiers
below were tried on that PC by switching them on (`GM_TIER`, `GM_D3D_LEVEL`, `GM_RENDERER`); a real weak PC and
Windows 10 have not been tried.

## Works in testing

- **The release as a player gets it**: the release zip, unpacked into folders with spaces and non-English letters
  in their path, with the cartridge dump beside the program. The first start imports the game, then
  **Preparing the Game** builds the game module (see Game module) and the game starts; later starts go straight into
  the game. Switching versions works: importing the other version replaces `userdata/game`, builds that version's
  module beside the first one, and importing the first version again needs no new build. On that PC the first start
  imported the game in 2.5 seconds and built the module in 58 seconds (3 s translating, 54 s compiling with 28
  compilers at once, 0.4 s linking; the American one in 60 s). With other programs busy it took 78 to 125 s, and 204 s
  with two compilers (`GM_BUILD_JOBS=2`). The window shows the time so far.
- **Without the compiler**: with the `toolchain` folder missing, the program imports the game and then stops with a
  message that says where to get the compiler. With llvm-mingw 20261020 unpacked beside the program (also one folder
  deeper, as Windows' Extract All puts it) or named by `GM_TOOLCHAIN`, it builds and runs the same way.
- Windows program: window, menu bar, the screen layouts (stacked, side by side, large top screen with a small bottom
  screen, the second screen in its own window, single screen), swapping the screens, picture shape, pixel smoothing
  and window sizes, all from the View menu and the Config windows. While one of the program's own windows is open
  (the Config windows, Game Information, Keyboard Layout, About, the Open dialog; not the log window), the game
  waits; it continues when the window closes, unless it was paused before. **F5** also continues a paused game.
  Screenshots (**F12**) are named in the log.
- Importing the real game from a decrypted cartridge dump: every hash checked, code decompressed, the code is the
  known European build (SHA-256 `FEEAA713...`, 1878 game files in the RomFS) or the known American one
  (`0E1BC13F...`, 1879 game files). Dumps whose header still says "encrypted" after decryption are recognised by
  their content. A dump that is another game is refused (the product code must start with `CTR-P-AGG`). A trimmed
  dump (`.trim.3ds`, without the unused end of the cartridge) imports the same files: tried with the European dump
  cut after its last partition. An encrypted dump is refused with a message that asks for a decrypted one.
- The self-test (`ProjectDarkMoon.exe --selftest`, result in the log) builds small test images and imports them: a
  decrypted one, a decrypted one whose header still says "encrypted", and an encrypted one, which must be refused.
- **Game module**: the game's code is not in the program. The program translates it into C++ and compiles that into a
  DLL of its own, `userdata/recomp/game-<id>-<kit>.dll` (id: hash of the game's code and the patch table; kit: hash of
  the headers and `module.cpp` the program carries, the flags they are compiled with, the module ABI version and the
  code generator's sources, `src/core/arm/kit.h`), before the first start of a version and again after an update of
  the program that changes the kit or the patch table. The Preparing the Game window translates the code (49,467
  functions in the European version, 49,487 in the American one), compiles the 54 files (52 of game code, the
  function table and `module.cpp`) with the compiler beside the program (as many at once as the free memory allows,
  400 MB each) and links them (66 MB). The new module is loaded once as a check, then the build folder is removed,
  and so is a module of the same version that an older kit made. A build needs 500 MB of free disk space while it runs; after
  Cancel, closing the program or a failed compile, the next build reuses the files already compiled (after a failed
  link it compiles them all again). `gmrun --build` does the same without a window. By hand:
  `gmrecomp userdata/game --gen --kit <folder>` writes the code and the kit and prints the flags and the module's
  name. The kernel loads the module when the game starts (the log names it), so one program serves every version.
  The code in the module runs as fast as code linked into the program.
- **Sound**: `dsp::DSP` replaces the sound processor's firmware with a mixer (24 voices, PCM8/PCM16/ADPCM, resampling,
  buffer queues, three gain sets into three mixes, the auxiliary buses for the game's own effects, the voice states
  the game's sound library waits for). It follows the firmware as the Azahar emulator describes it: the structures lie
  where the firmware puts them, a buffer address loses its low two bits, a buffer with a length below zero is left out
  (both found for this game), and a change of gain is ramped over one audio frame. Sound Config sets the volume (kept
  in settings.ini). The window plays it through waveOut. During development the window played nothing at first:
  `waveOutPrepareHeader` clears the "done" flag that the playing loop waited for, so no buffer ever reached Windows.
  Now a buffer counts as free until it is first written, and after 30 seconds the log says how much sound went to
  Windows and its loudest sample.
  A voice whose buffers have all played switches itself off, as the firmware does; that is how the game learns that a
  sound has ended and its voice is free. Before 2026-12-04 such voices stayed on, the game took them for busy, and
  after a while footsteps, doors and other effects went missing while the music played on. In the same 520-second run
  to the front garden (`gmrun --wav`, walking from 446 s) the old mixer ends with 18 to 23 voices on and 4 to 7
  playing, the new one with as many on as playing; walking there gives 3 to 17 sound starts every two seconds, the old
  mixer none or one. The log line every 2000 audio frames counts the voices on, playing and started. The game also
  asks for soft clipping: where the mix would go beyond full scale it is turned down at once and back up over about 60
  ms (the firmware's own curve is not known; Citra and Azahar clip hard). In that run 554 samples clipped without it
  and none with it; elsewhere the sound is unchanged.
  The game streams its music in buffers of 896 samples at 32000 Hz, a join every 28 ms. The resampler now runs on
  across each join, as Azahar's does; before 2026-12-04 every buffer started afresh, with a small jump in the wave
  there. On a 2 kHz test tone the old way leaves an error 36 dB below the tone, the new one 62 dB; in the run's title
  music the jumps that came every 917 samples are gone.
- **The game runs and is drawn** (ProjectDarkMoon.exe starts it once its game module is built; `build/gmrun.exe` runs
  it without a window): recompiled game code, a small 3DS kernel (`src/core/kernel`: threads on fibers,
  synchronisation, IPC) with the services `srv:`, `APT:U`, `fs:USER` (RomFS, save data, see Saves), `gsp::Gpu`
  (VBlank, memory fills, display transfers, texture copies, command lists), `hid:USER`, `dsp::DSP` (mixer, see Sound),
  `cfg:u` (language from Windows), `ndm:u`, `dlp:SRVR`, `err:f`, and the PICA200 as a software GPU (`src/core/gpu`):
  command processor, vertex shader unit, clipping, rasterizer with the GPU's fill rule, all texture formats with
  ETC1, the six texture combiners, per-pixel lighting with its lookup tables, fog, alpha/stencil/depth test,
  blending. Tested with screenshots in both versions: title screen, file select, new game, the opening cutscenes
  (ghosts, Luigi's house, Professor E. Gadd's bunker) and the first gameplay scene (Luigi in the bunker, E. Gadd's
  call on the bottom screen) look right, in German and in English.
- **Played by hand** (European version, in German, 2026-12-05): a new game from the opening into the first mission,
  up to the Poltergust 5000 and the first ghost fight, and the first two missions from a saved game, with sound and
  fast forward, without a stop. During development the game had stopped in the first ghost fight: it "touched unmapped
  memory at 00000000" while the program carried out its graphics commands. A draw whose index list lies outside the
  game's memory is now left out (and vertex data outside it reads as zero), and the log names the place in the
  program (`the access came from ...`). In a replay of the first mission the front garden stays silent until later in
  the mission, as the game's own script has it (there the music starts with the Poltergust scene, which a replay
  skips); inside the house it starts at once.
- **Saves**: kept per version of the game, as on a 3DS: `userdata/save/<title id>/` (European `0004000000076500`,
  American `0004000000055F00`), so the two versions never share or overwrite each other's files. The game saves
  right after a new file is started ("Saving..."); a profile saved in one run loads in the next. The files are
  written at once; the commit the game asks for afterwards has nothing left to do (the log notes it). The log names
  the save folder at each start. When the game formats its save data while files are there
  (it does so without asking when it cannot read the format information), they are put aside in
  `data-before-format-<date>-<time>` first (copied if another program holds one of them). A format file that another
  program holds is tried again for a second first: held for 0.3 seconds, the saves loaded; held for 1.5 seconds, they
  were put aside. Checked in the program with both
  versions: a new file saved in one run (`profile1.sav`, 3,895 bytes) is File 1 in the next run and continues into
  E. Gadd's bunker, also after Game > Reset and when the program was killed 0.2 seconds after the save. The game
  counts its play time with the clock the program gives it (2000-01-01 plus the time the game has run); a new file
  shows 0:00. Play time over longer play has not been checked yet.
- **Direct3D 11 renderer** (default; `gmrun --sw` or `GM_RENDERER=software` for the software GPU): vertex shader
  programs translated to HLSL and run on the graphics card, one pixel shader for the texture combiners, lighting
  and fog, render targets kept on the card. The game reuses its video memory for several pictures per frame; the
  renderer keeps them side by side and tracks which bytes each one still owns, so pictures never need to be read
  back except for the screens. Checked against the CPU path: 24 screenshots through the opening match pixel for
  pixel; `GM_VS_CHECK=1` compares the card's vertex shader outputs with the CPU interpreter's over many draws.
- **Internal resolution**: the card draws at 1x to 6x the 3DS resolution (View > Internal Resolution; `gmrun
  --scale` goes up to 8x). "Fit the window" follows the window size: at most 1x in software, 2x on the low tier, 4x
  on the integrated tier and 6x otherwise. The pictures in memory stay at 1x (read back by sampling, uploads
  enlarged). The screens come straight from the card, one frame late, so it is never waited for. Textures have
  mipmaps; the shell shrinks larger pictures through mipmaps too (no shimmering).
- **Shadows**: the shadow pass (fragment mode 3: 24-bit depth and penumbra per pixel, kept only when closer,
  W-buffer depth) runs on the card with atomic writes at feature level 11_0, and below that in two float planes per
  map with MIN blending (`GM_SHADOW_MODE=uav|planes|off` chooses for tests). Shadow textures (unit 0 type 2) are
  compared, not sampled, with four filtered taps, the bias and the perspective divide of 0x8B. The software GPU does
  the same (checked on the first gameplay scene).
- **Lighting tables**: the step to the next entry is sign and magnitude (1.0.11), not two's complement. Read
  wrongly, every falling table became a sawtooth (fine flickering stripes on trees, grass, walls). Checked on the
  game's own tables: 767 jumps before, none after. The shadow no longer darkens a light's ambient part.
- **Weaker PCs**: the log names this PC's tier ("gpu: this PC's tier: ..."): software (WARP or no Direct3D 11
  card), low (feature level below 11_0, at most 2 logical processors or at most 4.5 GB of memory), integrated (less
  than 1 GB of video memory of its own) or normal. Decoded textures are kept up to 256 MB with at most 4.5 GB of
  memory, else 1 GB (`GM_TEXTURE_BUDGET_MB`); vertices on the card up to 512 MB, at most a quarter of the card's own
  memory, 128 MB on the low tier. Translated vertex shaders compile in the background while the CPU draws
  (`GM_SHADER_SYNC=1` waits for them); the program's own shaders are kept in `shadercache` as well. Without a
  Direct3D 11 card the window uses WARP and the game the software GPU. Laptops with two graphics chips are asked for
  the fast one. Each frame waits while the card is more than two frames behind. With only Microsoft's Basic Render
  Driver (no graphics driver installed) the game uses the software GPU as well, which draws about four times as fast
  as Direct3D on the processor. To try them on a fast PC: `GM_TIER=software|low|integrated`, `GM_D3D_LEVEL=10_1|10_0`,
  `GM_RENDERER=warp|software`. Tried that way: in a 1904x973 window "Fit the window" draws at 5x on the normal tier
  (6x needs a larger screen), 2x on the low tier and 1x in software. Feature levels 10_0 and 10_1 run on the low tier
  with the shadow planes at 98 to 101 % of real time. With 2 logical processors (low tier) the game skips up to 129 of
  605 frames in ten seconds until its vertex shader is on the card after 18 seconds, then keeps 100 %; with 4 (normal
  tier) the shader is there after 14 seconds. The software GPU keeps 99 % of real time with 28 logical processors and
  61 % with 4; WARP 27 % and 14 %.
- **60 FPS** (Game menu, on by default): the game measures its own time (system tick), so its frame rate does not
  set its speed, but its frame limiter has an off-by-one (it stores the VSync count read before waiting): it drew
  about 120 frames a second with uneven steps and showed every second one. Two instruction words at 0x117CA0 fix
  it (same in the European and American versions, src/core/patches.cpp). The fix applies only where the 12 words
  from 0x117C88 have the SHA-256 it expects; the program holds no copy of them and takes the words it replaces from
  the loaded game. The recompiler compiles both versions of the words and the switch picks one while the game runs; the interpreter gets
  them written into memory by the game's own thread between frames. Result: 60 even frames a second in the window at
  4x with half the drawing work (120 s of the opening in gmrun: 82,981 command lists and 4.1 million draws without
  the fix, 41,680 and 2.0 million with it; `gmrun --fps60 0|1`) and about 30 % less processor time (1.14 instead of
  1.62 cores in the window). The log's "new pictures a second" counts at most one per VBlank, so it shows 60 either
  way.
- **Vertices stay on the card**, keyed by a hash of the bytes they were made from (the same model in the next
  frame is not loaded again). Translated vertex shaders are kept in `shadercache`, named by the game's shader
  program and by a hash of the whole translation (a newer translator never picks up an old file; one that fails to
  load is made again). They are made from the game: they stay on the player's PC.
- **Fast forward**: hold C (Config > Controls: "Fast Forward") or hold the left stick pressed in, and the game runs at
  up to twice real time. Every frame is drawn and every second one is shown. (At first, during development, fast
  forward ran as fast as the PC could and left the drawing of three frames in four out. That broke pictures the game draws once and keeps, such
  as the map on the bottom screen, which stayed turquoise in the front garden.) The sound keeps its pitch: when more
  of it waits than about 90 ms, it is shortened smoothly (`src/shell/stretch.h`: 40 ms pieces joined where their waves
  match, with an 8 ms crossfade, as SoundTouch does it), which also catches up after a hold-up. Before 2026-12-04 the
  sound thread cut a piece out of it about 50 times a second, and fast forward crackled. On a test signal at twice
  real time the old way gives 495 jumps in the wave, the new one none, also around a deliberate 0.3 s stop: when the
  sound runs out (the game behind real time, held up or paused, or a sound card whose clock runs a little fast), it
  fades out over a few milliseconds and back in instead of jumping to silence, and the log counts it at the end. A PC
  that reaches only 1.3 to 1.5 times real time gets the shortening at the game's speed; before, it started and
  stopped up to 14 times a second there (in a simulation of the sound thread).
- **Keys**: B (run) is Shift. While the program is in front, the Windows shortcuts for Sticky Keys (Shift five
  times), Filter Keys (right Shift held) and Toggle Keys (Num Lock held) are off for this Windows session only, as
  Microsoft recommends for games. When the program is left or closed they come back as the player's stored Windows
  settings say (the program never writes those), so a second copy of the program cannot leave them off, and after
  a copy that was killed the next one puts them back. Tested with two copies at once and a killed copy. F5, Pause,
  F11, F12 and Alt+Enter also work while Shift is held.
- **Speed**: in the window the game keeps real time (60 frames per second) through the title, the opening and the
  first gameplay scene, in both versions. When it falls behind, every frame is still drawn and only the window's
  picture is left out (at most three in a row), so pictures the game draws once and keeps stay right; on a slow PC
  this catches up less than leaving draws out did. Earlier in development the front garden fell behind at 5x the 3DS
  resolution (a 1920x1080 window): a frame took 17.2 to 17.8 ms, 84 to 86 % of real time, and about 290 of 515 frames
  in ten seconds were not shown, which a player saw as judder while walking up the garden. The game copies its whole
  bottom screen picture every frame (a TextureCopy of a tiled picture), and that copy went through the processor: read
  back from the card and loaded up again. It now stays on the card, and the window's picture is turned upright on the
  card as well. In the same window a frame in the front garden now takes 4.8 to 5.1 ms and the picture about 4.5 ms,
  at 100 % of real time with every frame shown (at 4x, a 1600x960 window: 4.9 ms and 2.2 ms). In 30-minute runs during
  development it kept 100 % of real time (107,448 frames in 1,790 seconds, 656 of them skipped). On a first start
  the game's large vertex shader compiles in the background for about 7 seconds (up to 20 with other programs busy);
  until then the processor draws with it. The log (`userdata/projectdarkmoon.log`) prints the speed every ten seconds,
  counted from the last start, reset or pause: frames, how many were shown, and how long a frame (the game and its
  drawing) and a picture took.
- **Memory**: in 30-minute runs (normal and low tier) and a 15-minute fast-forward run the program does not grow:
  about 630 MB of private memory, a working set of about 420 MB and 235 MB on the graphics card, with flat handle
  and thread counts.
- Test options (`--screenshot`, `--wait`, `--layout`, `--size`, `--fit`, `--autopress`, `--autotouch seconds`
  (touches the middle of the bottom screen that often, which answers the calls), `--lang N` (the game's language
  in the 3DS numbering, 1 = English; otherwise it follows Windows), `--data folder`, `--fast`, `--mute`,
  `--fps60 0|1`) change that run only: settings.ini is then not written, and `--data` keeps the player's
  saves and screenshots untouched. `tools/hidden-run.ps1` starts the program on an invisible desktop (`--run
  --screenshot file --wait seconds`), always with `--mute`.
- **American version** (`CTR-P-AGGE`, "Dark Moon"): runs as an American console from the title through the opening
  to the first gameplay scene, with sound, English text and at 60 frames a second, with its own game module
  (66 MB) built by the program.
- Other versions: the importer accepts every `CTR-P-AGG?` cartridge; the console's region and country follow the
  imported version (Europe, America with English/French/Spanish, Japan; Japanese not tested: no image here). Each
  version gets a game module of its own, named by the hash of its code, and compiled code is only used for the
  version it was made from (the program builds the module of a version before its first start; only `gmrun` without
  `--build` runs a version without its module, in the interpreter, slowly).
- Recompiler, stage 1 (`build/gmrecomp.exe userdata/game`): finds the game's functions from the entry point, the
  function pointers in the data, the literal pools and the places where functions start. Result on the European
  build: 49,446 functions (49,239 ARM, 207 Thumb), 1.8 million instructions, 585 jump tables; 94.2 % of the code
  segment is identified as code, literal pools or tables, the rest is mostly strings and tables. Writes
  `userdata/recomp/functions.txt` and `marks.bin` and prints the report.
- Recompiler, stage 2 (`build/gmrecomp.exe userdata/game --gen`): writes every function as C++ to
  `userdata/recomp/gen` (49,467 functions, 2.06 million instructions, in 52 files and a function table, about
  200 MB; only 616 rare instructions go through the interpreter core). On the test PC the compiled code runs about
  1.8 billion ARM instructions per second.
  `gmrun --use first:end` finds a wrongly compiled function. This code is made from the game: it stays on the
  player's PC, never committed or shipped.
- ARM decoder (`src/core/arm`, shared by the interpreter and the code generator): ARMv6K ARM and Thumb with VFPv2.
  Checked with `build/gmdecodecheck.exe` against llvm-objdump on every instruction the recompiler finds: all of the
  about 1.81 million have the same mnemonic, apart from 17 conditional `bkpt` (the game's assertion traps) that LLVM
  does not accept. Only names are compared so far, not operands. The recompiler uses the decoder to reject data that is not
  valid code.
- Recompiler entries found while running: `GM_INTERP_STATS=1 gmrun ...` lists where the interpreter ran and
  adds those function starts to `userdata/recomp/entries-<hash>.txt` (one file per game version, named by the hash
  of its code). `gmrecomp --gen` and the program's own build compile them as well; those found so far for the
  European and American versions are built in (`tools/recomp/known_entries.cpp`).
- Test tools: `gmrun --seconds N --tap A:14 --every A:14-400/1.5 --touch x,y:20 --shots 10 --shot prefix --frameskip N
  --draw-from T --wav file --screens --profile file --lang 3` (`gmrun --help` lists them); debugging: GM_INTERPRET /
  GM_WATCH (functions to interpret, addresses to log), GM_DSPLOG, GM_DSPDUMP.

## What the game needs (from its code)

- System services: `APT:U`, `fs:USER`, `gsp::Gpu`, `hid:USER`, `dsp::DSP`, `cfg:u`, `ac:u`, `ndm:u`, `srv:`; network
  and Download Play (`soc:U`, `http:C`, `dlp:*`) only for multiplayer
- System calls: 0x01 0x03 0x08 0x09 0x0A 0x0B 0x0C 0x13 0x14 0x17 0x18 0x19 0x1E 0x1F 0x20 0x21 0x22 0x23 0x25 0x27
  0x28 0x29 0x2D 0x32 0x35 0x37 0x38 0x3A 0x3C
- Game files: Next Level Games archives (`.data` + `.dict`, 755 pairs), Wwise sound banks (`.bnk`, one `.pck` of
  352 MB)
- Floating point: VFPv2 throughout (ARM11 MPCore)
- The system font (APT GetSharedFont): the game opens it but draws its text with its own fonts
  (`art/fe/febundlefonts*`). The font is part of the console, not the game; a copy from the player's own 3DS can
  be put at `userdata/shared_font.bin`. Without it the log notes the missing font once; nothing is missing on screen.

## Known problems

- The Preparing the Game window counts finished files: with many files compiling at once it stays at 1 of 54 for
  half a minute before it moves on (the time so far below it keeps counting).
- Saves are written straight into the save files, not into a copy that replaces them when it is complete. If the
  program is killed or the PC loses power while the game saves, the file being written can be damaged.
- At feature level 10_0 depth buffers are not read back, and only uniform ones are loaded from memory.
- The software GPU (fallback without Direct3D 11) shows a few bright speckles on Luigi's hand and the vacuum; the
  Direct3D 11 renderer does not.
- Sound Config stops the game like the other windows, so a new volume is heard only after OK.

## Not yet

- Playing past the first two missions by hand (the American version past its first gameplay scene), a gamepad in the
  window, a real weak PC and graphics cards below feature level 11_0, Windows 10, the Japanese version, the remaining
  services as the game asks for them.
- Separate volumes for the music, the sound effects and the voices: the mixer cannot tell the game's sounds apart yet.
