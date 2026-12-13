# ki-recomp

Exploratory static recompilation of **Killer Instinct** (Rare/Midway arcade,
1994; MIPS R4600 little-endian) to C++, with macOS Apple Silicon as the first
host and a portable runtime (C++20, CMake; SDL2 only for the windowed player).

Current state: the whole game is recompiled and plays natively, with sound, in
a window or headless. It starts from the player's MAME set like the arcade
board: the boot ROM is recompiled too and unpacks the game. Attract mode, coin,
character select, fights, game over and high scores all work. The DCS sound
board (an ADSP-2105 DSP) is emulated; its output matches MAME sample for sample. Real game code is translated automatically
from MIPS to C++. The validated code is six functions (FPU code, a `switch` with
a jump table, integer code) and the whole call subtree of a drawing routine,
which writes to the framebuffer. All of it matches MAME bit for bit (CPU and FPU
registers and all of RAM) on 52 captured calls, 35 of them made by the game
itself. The translator handles 562 of the 567 functions
reached by `jal`.

## Play a release build (macOS, Apple Silicon)

1. Download `KIRecompiled-macOS-arm64.zip` from the
   [releases](https://github.com/kilnan/ki-recomp/releases) and unzip it.
2. On first launch macOS blocks the unsigned app: open **System Settings →
   Privacy & Security → Open Anyway**, or run
   `xattr -dr com.apple.quarantine /path/to/KIRecompiled.app`.
3. When asked, drag onto the window the folder with your MAME `kinst` set:
   `kinst.zip` (BIOS v1.5d) and `kinst.chd`, or a `.zip` that contains
   `kinst.chd` (extracted once into the preferences folder). The app checks
   every file against MAME's SHA1 and remembers the folder.

No game data is included: the app contains the recompiled program code and
starts it from your ROM like the arcade board, from the reset vector. Settings
and high scores the game writes to its disk are kept in
`~/Library/Application Support/kilnan/KIRecompiled/`. Keyboard and gamepad
controls are listed under [Play it](#play-it-sdl2-window).

Unofficial fan project, not affiliated with or endorsed by Rare, Midway,
Nintendo or Microsoft.

## Development

- Findings, sources, open questions and next step: [docs/TECHNICAL_NOTE.md](docs/TECHNICAL_NOTE.md)
- Proof results per case: [poc/SUMMARY.md](poc/SUMMARY.md). The full report with the original
  instructions and the generated code is produced locally in `poc/out/REPORT.md` (ignored by Git).

## Layout

| path | what |
|---|---|
| `tools/kirecomp/kirecomp.py` | MIPS III (LE) -> C++ translator, decoder: rabbitizer |
| `runtime/` | guest runtime: CPU context, memory map, arithmetic/unaligned helpers; board model (`kinst_board`), DCS sound board (`dcs`) |
| `third_party/adsp2100/` | ADSP-2105 DSP interpreter derived from MAME (BSD-3-Clause) |
| `src/ki_run.cpp`, `src/ki_play.cpp` | headless runner and SDL2 player of the whole recompiled program |
| `tests/dcs_replay.cpp` | DCS model against a MAME capture of sound commands and audio |
| `tools/mame_capture.py` | captures CPU state and RAM around one call of a function in MAME |
| `tests/compare_case.cpp` | replays a capture through the recompiled code and diffs everything |
| `tests/mutation_check.py` | negative control: injects translation bugs, checks they are caught |
| `tests/runtime_selftest.cpp` | helper semantics on synthetic values (no game data) |
| `poc/cases.txt`, `poc/run_captures.sh` | the capture cases of the proof |
| `poc/make_report.py` | regenerates `poc/SUMMARY.md` and the local `poc/out/REPORT.md` |
| `tools/check_data.py` | verifies your ROM files against MAME's hashes |
| `tools/extract_game_code.sh` | unpacks the game code from the U98 boot EPROM (kipack) |
| `tools/mame_verify_extraction.py` | checks the unpacked code against DRAM in MAME |
| `tools/mame_code_coverage.py` | which guest code MAME executes (DRC block log), optionally while playing |
| `tools/mame_inputs.py` | scripted inputs (coin, start, random buttons), timed on emulated frames |
| `tools/mame_run.py` | runs MAME with a wall-clock timeout; never leaves orphaned emulators |
| `data/`, `traces/`, `poc/out/`, `build/` | **ignored by Git**: game data, captures, game-derived reports and generated code stay local |

## Requirements

### macOS (arm64)

```sh
xcode-select --install                 # Apple clang (C++20)
brew install cmake ninja python mame rom-tools   # rom-tools provides chdman
python3 -m venv .venv && .venv/bin/pip install rabbitizer==1.16.2
```

`mips-linux-gnu-binutils` (Homebrew) is optional, for `objdump` listings.
Tested with Apple clang 21, CMake 4.4, MAME 0.289, rabbitizer 1.16.2.

### Linux

Debian/Ubuntu: `apt install g++ cmake ninja-build python3-venv libsdl2-dev`, the
same venv, and configure with `-DKI_PYTHON=.venv/bin/python`. Tested on Debian
12 arm64 (GCC 12, CMake 3.25) in Docker, image definition in
`tools/docker/Dockerfile.linux`:

```sh
docker build -t ki-linux -f tools/docker/Dockerfile.linux tools/docker
docker run --rm -v "$PWD":/src:ro ki-linux sh -c \
  'cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DKI_PYTHON=/venv/bin/python && cmake --build /build && cd /build && ctest'
```

The Linux build gives the same audio and framebuffers as the macOS one, bit
for bit (1200 frames of attract mode compared).

### Windows (x64)

Native build in an [MSYS2](https://www.msys2.org/) **UCRT64** shell (the
MINGW64 environment should work the same way; not tested):

```sh
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,python,SDL2} zip unzip
python -m venv .venv && .venv/bin/python -m pip install rabbitizer==1.16.2
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DKI_PYTHON=$PWD/.venv/bin/python.exe
cmake --build build && ctest --test-dir build
```

- `build/ki_play.exe` then also starts outside MSYS2: the build copies
  `SDL2.dll` next to it, plus `SDL3.dll` and `libiconv-2.dll`, because MSYS2's
  SDL2 is sdl2-compat.
- There is no `chdman` in this setup. `ki_play --data` reads `kinst.chd`
  directly; `ki_run` needs the raw image `data/kinst.img`, which you can make
  with `chdman extracthd` on another machine.
- `tools/package_windows.sh VERSION`, run in the same shell, builds
  `dist/KIRecompiled-Windows-x64.zip`: `ki_play.exe`, the official
  `SDL2.dll` (downloaded and checked by SHA256), README and licenses, and no
  game data. Pass the venv with
  `KI_CMAKE_ARGS=-DKI_PYTHON=$PWD/.venv/bin/python.exe`.
- Settings, high scores and the remembered data folder are kept in
  `%APPDATA%\kilnan\KIRecompiled\`.
- The Windows build targets x86-64-v2 (SSE4.2: Intel from 2008, AMD from
  2011), so the HD floors' `std::floor` is one instruction instead of a call.
- The HD picture is drawn on the CPU, on several threads (half the logical
  CPUs, at most 8; `KI_HD_THREADS=n` to change it). On a Ryzen 7 2700X the
  slowest fight frames of the sky stage went from 19 to 11 ms, with the same
  pictures.

Tested on Windows 11 x64 with MSYS2 UCRT64, GCC 16.2, CMake 4.5 and SDL2
2.32 (sdl2-compat) on a 4K display at 200% scaling:

- **Headless:** `ki_run --boot rom` gives the same framebuffers and WAV as
  macOS, bit for bit. Compared: 1200 frames, a framebuffer every 60 frames,
  plus the save/load-state run at frames 5000/5100.
- **Player:** `ki_play` (built, and from the release zip in a clean folder)
  starts, plays sound and reacts to the keyboard (coin, start, character
  select). R (reset, which restarts the process) works, also with spaces in
  the paths. The window is sized by the display's DPI.
- **HD and 3D:** checked with part of the HD pack (6,540 of its 49,352 files)
  on an NVIDIA GTX 1660. `--hd-pack` and `--model3d` work in `ki_run` and
  `ki_play`: the 3D fighters are drawn on the GPU through a WGL OpenGL 4.1
  context.
  - On the same partial pack, `ki_run`'s HD statistics are the same as on
    macOS, and the SD frame is equal byte for byte.
  - The HD frame differs from macOS only as two GPUs do: 6.5% of the pixels,
    almost all by a few levels.
- **Not tested:** gamepads (none connected); the full HD pack; `--scenery`
  (loaded without errors, but not seen on its stage); the MAME-based tools;
  the capture tests (`traces/` was not available, so `ctest` runs only
  `runtime_selftest`); MSVC.

## Game data (not included, never committed)

Put the MAME `kinst` set (BIOS v1.5d) in `data/roms/kinst/`:

| file | size | CRC32 | SHA1 | needed now |
|---|---|---|---|---|
| `ki-l15d.u98` | 512 KiB | 7b65ca3d | 607394d4ba1713f38c2cb5159303cace9cde991e | yes |
| `u10-l1` ... `u36-l1` (8 files) | 512 KiB each | see `tools/check_data.py` | | for sound (and for MAME to start) |
| `kinst.chd` | 131 MB disk | content SHA1 81d833236e994528d1482979261401b198d1ca53 | | for the gameplay cases |

Hashes are from MAME `src/mame/rare/kinst.cpp` (`ROM_START(kinst)`). Verify the
CHD with `chdman info -i kinst.chd`. `tools/make_blank_chd.sh` creates an empty
disk with the right geometry. MAME boots it, with a checksum warning, far enough
for the boot-time cases, which are marked `--blank-disk` in `poc/cases.txt`
and always use it.

```sh
python3 tools/check_data.py            # verify the files you supplied
tools/extract_game_code.sh             # -> data/kipack-out/rom-{0,1,2}.bin
tools/make_blank_chd.sh                # needed by the --blank-disk cases
python3 tools/mame_verify_extraction.py   # optional: rom-0 == DRAM in MAME
```

## Build and run the proof

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build                     # recompiles the functions in KI_FUNCTIONS
poc/run_captures.sh                     # MAME captures -> traces/poc/ (see note on timing)
cmake -S . -B build && ctest --test-dir build   # one test per capture + self-test
python3 tests/mutation_check.py build traces/poc
python3 poc/make_report.py              # -> poc/SUMMARY.md, poc/out/REPORT.md
```

Capture times:
- **Boot-time DRC cases:** seconds each.
- **Gameplay cases** (`--play`, real disk): 1-5 minutes each.
- **Interpreter cases:** cases that set registers (`syn-*`, except `syn-fpu-*`, which
  inject memory only) and the `*-interp` cross-checks use MAME's MIPS interpreter,
  whose boot is much slower.

The whole set takes roughly 30-40 minutes. `ONLY=<regex>` selects cases, `JOBS`
sets parallelism (default 3; each MAME uses a full core) and `OUT_DIR` writes
elsewhere, for example to check that captures reproduce. The function list is
the CMake cache variable `KI_FUNCTIONS`.

Code reached by MAME during scripted play (needs the real `kinst.chd`):

```sh
.venv/bin/python tools/mame_code_coverage.py --out traces/coverage --seconds 180
```

Survey of the whole code image (translation coverage, no validation):

```sh
.venv/bin/python tools/kirecomp/kirecomp.py --image data/kipack-out/rom-0.bin \
    --vram 88000000 --discover --out build/survey/all.cpp
```

## Run the whole program (headless)

`cmake --build build` also builds `ki_run`, the whole game recompiled (every
entry point the translator finds) on a model of the board. It covers I/O, the
IDE drive on a raw disk image, VBLANK, the COP0 timer and interrupts. It starts
from the state the original boot ROM leaves when it enters the game, captured
once in MAME:

```sh
.venv/bin/python tools/mame_capture.py --func 88000000 --seconds 30 capture --hit 1 \
    --entry-only --out traces/bootstate
chdman extracthd -i data/roms/kinst/kinst.chd -o data/kinst.img
build/ki_run --boot traces/bootstate --disk data/kinst.img --rom data/roms/kinst/ki-l15d.u98 \
    --frames 600 --dump-every 60 --out traces/run     # framebuffers as PPM
```

`--boot rom` instead starts at the reset vector: the recompiled boot ROM
unpacks the game itself (no snapshot needed). Its state at the game's entry
equals the MAME snapshot byte for byte. `KI_TRACE_IDE=1` logs disk commands,
`KI_TRACE_VRAM=1` framebuffer flips.

### Play it (SDL2 window)

```sh
build/ki_play --data data/roms/kinst     # folder with kinst.zip or its files, and kinst.chd
```

This is the release mode: start at the reset vector from the MAME set, with
sound. Without `--data`, the last folder is used, or the window asks for one
to be dropped onto it. For development, the old form still works:
`ki_play --boot traces/bootstate|rom --disk data/kinst.img --rom data/roms/kinst/ki-l15d.u98
[--sound-roms DIR] [--mute]`. `ki_run --sound-roms DIR --wav-out FILE` records the
audio of a headless run.

`tools/package_macos.sh VERSION` builds the portable app bundle in `dist/`
(SDL3 and sdl2-compat built from source for macOS 11, bundled; ad-hoc signed)
and checks that it loads only its own libraries.

**Player 1**

| key | action |
|---|---|
| arrows | move |
| A / S / D | high attack: quick, medium, fierce |
| Z / X / C | low attack: quick, medium, fierce |
| 1 | start |
| 5 | coin |

**Player 2**

| key | action |
|---|---|
| I / J / K / L | move |
| Q / W / E | high attacks |
| T / Y / U | low attacks |
| 2 | start |
| 6 | coin |

**Gamepads** (default: Xbox layout; first pad = player 1, second = player 2;
**G** opens the setup screen to see which pads are connected, test them and
rebind any input; bindings are saved in `pad_map.txt` in the preferences folder)

| button | action |
|---|---|
| d-pad / left stick | move |
| X / Y / RB | high attack: quick, medium, fierce |
| A / B / RT | low attack: quick, medium, fierce |
| Start (Nimbus: Menu) | start |
| Back or LB | coin (LB for pads without Back, like the SteelSeries Nimbus) |

**Other keys**

| key | action |
|---|---|
| G | controller setup: connected pads, live test, rebind every input (saved) |
| key left of 1, or F1 | console over the top half of the picture (the game keeps running): `help` lists the commands, e.g. `pause`, `stage 12`, `opponent orchid`, `3d off`, `models`, `model NAME` (another 3D model for the same fighter, without restarting). Enter runs, Up/Down recall, Tab completes, Esc closes. `--console "cmd; cmd"` runs commands at start |
| V | 16:9 / 4:3 (remembered; also `--aspect 16:9`): the sides continue the picture's edges, and on stages drawn from a wide panorama (6, 7, 8) show the real background, in HD |
| F11 or Alt+Enter | full screen on/off (also `--fullscreen`): borderless, the desktop's resolution, the picture centred |
| P | pause (H still works, to compare) |
| R | reset (restarts like switching the board off and on) |
| F6 / F7 | opponent / stage of the next fight: the game's, then each in turn (title bar; on a Mac keyboard hold Fn) |
| H | HD sprites on/off (with `--hd-pack DIR`) |
| F5 | save the state (taken at the next frame) |
| F9 | load the saved state |
| F2 | test switch |
| Tab | unthrottled (no sound while on) |
| Esc | quit |

### HD sprites and stages

`ki_play --hd-pack DIR` draws the game with upscaled sprites and stages. How a
pack is made (extraction, SeedVR2 upscaling, packing) and what is done so far:
[docs/HD_PIPELINE.md](docs/HD_PIPELINE.md). Packs are derived from the game
and are not distributed.

### Lighting of the 3D fighters

With `--model3d`, fighters are lit in one of two modes:

- **dynamic** (default): the light comes from the stage on screen. Once per
  frame, before the first fighter is drawn, the HD picture (the stage alone,
  rows below the HUD) is reduced to 64x32 and smoothed over frames. From it
  come an L1 spherical-harmonic ambient (the picture spread over the half
  sphere behind the fighters, mirrored and dimmer for the half in front), a
  small mip-mapped copy the fighters reflect, and the colours of the key, fill
  and two rim lights (key on the side where the picture is brightest; exposure
  follows the stage's brightness, within limits). On 3D stages with a `fire`
  line in their `.k3s.txt` (and `tone` light > 0) the fire also lights the
  fighters, projected through the stage camera, with a gentle flicker.
- **classic**: the fixed studio lights of before (identical on every stage).

**Effect lights** (dynamic mode): sprites drawn by the game that give light
become short-lived coloured point lights (fast attack, about 30% left after 3
frames) on the fighters, and a pool of light on the floor of 3D stages. A
sprite counts as an effect if its header is in the shared effects area
(`0x88090000-0x880a1000`; the HUD starts at `0x880a1000`), or if it belongs to
a fighter's data (`0x880b1400-0x885b1000`, below the stage file) whose model
was drawn in the same frame (its projectiles: Fulgore's plasma, Glacius' ice,
Cinder's fire; a fighter sprite shown *instead* of its model, e.g. a pose the
model lacks or a flash, is ignored). How much light, and its colour, is measured
on the pixels the blitter call itself drew, in its palette: only bright pixels
with a pale core count (blood and dust give none). Lights from effects drawn
after the fighters take effect on the next frame.

Switches: `KI_LIGHT=classic|dynamic`, `KI_LIGHT_FX=0` (no effect lights), or
the console: `light classic`, `light dynamic`, `light fx off|on`. Per stage, in
`.k3s.txt`: `fire_colour R G B STRENGTH` and `light_mix SCENE AMBIENT` (how much
of the picture's colour the fighters take, ambient strength). For trying looks:
`KI_LIGHT_TUNE=take,ambient,key,fx,reflection,saturation,boxes,front`
(defaults `0.4,1,1.5,4,1.1,0.6,1.6,0.9`), `KI_LIGHT_TRACE=1` logs the scene
light and every effect light.

### Choosing opponents and stages

`ki_play --opponent orchid,eyedol --stage 10,1` sets the coming fights in turn:
the first is against Orchid on stage 10, the second against Eyedol on stage 1,
and so on. Opponents can be given by name or number:

| Number | Character |
|---|---|
| 0 | jago |
| 1 | combo |
| 2 | spinal |
| 3 | thunder |
| 4 | glacius |
| 5 | fulgore |
| 6 | cinder |
| 7 | sabrewulf |
| 8 | orchid |
| 9 | riptor |
| 10 | eyedol |

Stages are numbered 0–15. Of these, 6–9 are night variants of the rooftop and the game uses 6 for all four. The opponent applies to the fighter the game controls. In a two-player game only the stage is changed.

### Debugging against MAME
- `build/ki_run --inputs FILE` replays a scripted session; generate one with
  `tools/make_input_script.py`.
- `--call-log-from N` logs function entries.
- `--dump-at ADDR[:N]` saves the state at the N-th entry of a function, in the
  snapshot format.
- `tools/mame_snapshot.py` takes the same kind of snapshot in MAME, mid-game.
  `ki_run --boot` starts from either kind of snapshot.
- With `-DKI_BUILD_TRACE=ON`, `ki_run_trace --trace-out` writes one PC per
  executed instruction, to diff against a MAME `trace` log.
- `tools/mame_dcs_capture.py --seconds 150 --out traces/dcs_play` records the
  sound commands of a MAME session and its audio at 31250 Hz;
  `build/dcs_replay traces/dcs_play data/roms/kinst` replays the commands on the
  DCS model and compares the output with MAME's, sample by sample.

## License and game data

The code in this repository is released under the [MIT License](LICENSE).

It covers only the code written for this project. Killer Instinct and every
file derived from it belong to their rights holders and are neither included
nor licensed here. That covers ROMs, the disk image, extracted images, MAME
captures, the generated C++ (`build/gen/`) and the full report (`poc/out/`).
You need your own copy of the game. Release builds contain the compiled
recompiled code, as other static recompilation projects do, but no game data.

Third-party projects:

- **MAME** (BSD-3-Clause for the files consulted) is used as documentation and
  as an external reference emulator. The ADSP-2105 core in
  [`third_party/adsp2100/`](third_party/adsp2100) is derived from MAME's ADSP-21xx
  core and keeps its BSD-3-Clause license and copyright notice (Aaron Giles);
  see the README there. The DCS board model (`runtime/src/dcs.cpp`) is written
  for this project, following MAME's `dcs.cpp` as its specification.
- **N64Recomp** (MIT) is used as documentation.
- **rabbitizer** (MIT) is installed with pip.
- **ki-rom** (AGPL-3.0-only): its kipack tool is built and run as a separate
  program by `tools/extract_game_code.sh` at build time. Release builds do not
  use it: the recompiled boot ROM unpacks the game.
- **libchdr** (BSD-3-Clause) and the **miniz** it bundles (MIT) are fetched by
  CMake at a fixed revision to read `kinst.chd` and `kinst.zip`.
- **SDL3** and **sdl2-compat** (zlib) are bundled with the macOS app.

Apart from `third_party/adsp2100/`, no source code from these projects is
included. Code reused from them must keep its original copyright notice. Code
from ki-rom cannot be included without changing this project's license.
