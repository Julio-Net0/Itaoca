# Itaoca: Voxel Engine Experiment

[![CI](https://github.com/Julio-Net0/Itaoca/actions/workflows/ci.yml/badge.svg)](https://github.com/Julio-Net0/Itaoca/actions/workflows/ci.yml)

A minimalist Minecraft-inspired voxel engine built from scratch in **C17** on **GLFW** and **OpenGL**. Infinite procedural terrain, biomes, threaded chunk generation and a persistent world, written with a focus on memory management, static-analysis cleanliness and squeezing the most out of the CPU and GPU.

*Itaoca* comes from Tupi: *itá* (stone) + *oca* (house), a stone house or a cave. The project was previously called MineGame, and releases up to v0.4-beta keep that name.

## ⬇️ Downloads

Every push to `master` is built for Linux and Windows automatically. Pick a permanent version, or the newest build of the day.

|  | **Latest release** | **Nightly build** |
|---|---|---|
| | [Release page](https://github.com/Julio-Net0/Itaoca/releases/latest) | [Release page](https://github.com/Julio-Net0/Itaoca/releases/tag/nightly) |
| 🐧 Linux | [MineGame-linux-x86_64.zip](https://github.com/Julio-Net0/Itaoca/releases/latest/download/MineGame-linux-x86_64.zip) | [Itaoca-linux-x86_64.zip](https://github.com/Julio-Net0/Itaoca/releases/download/nightly/Itaoca-linux-x86_64.zip) |
| 🪟 Windows | [MineGame-windows-x86_64.zip](https://github.com/Julio-Net0/Itaoca/releases/latest/download/MineGame-windows-x86_64.zip) | [Itaoca-windows-x86_64.zip](https://github.com/Julio-Net0/Itaoca/releases/download/nightly/Itaoca-windows-x86_64.zip) |
| | a published version, kept forever | the newest `master` commit, replaced on every push |

**Extract the archive and launch the executable from inside the extracted folder** — assets are loaded relative to the working directory. See **[Releases](docs/releases.md)** for platform requirements and the difference between the two.

## ✨ Features

**World generation.** Terrain is infinite and generated on the fly from a seed: fBm Perlin noise carves mountains, valleys and underground caves, with water filled up to sea level. A multi-noise climate field — temperature and humidity, plus a depth axis derived from the surface — selects a biome per 4×4×4 cell, so biomes are addressable in X, Y *and* Z. Every biome is a JSON file declaring its own block palette, its grass and foliage tints, and the structures and flora that grow in it.

**Structures and flora.** Trees are JSON prefabs stamped during generation, placed by a seed-deterministic hash and given a random rotation or mirror so a handful of models never look like a clone grid. Structures spanning a chunk border resolve without any cross-chunk write: each chunk independently re-derives every structure whose bounding box reaches into it and clips the stamp to its own bounds. A separate decoration pass scatters tall grass and flowers, drawn as cross-shaped alpha-cutout billboards.

**Rendering.** Chunk meshes are built with greedy meshing — adjacent faces of the same block merge into single quads, cutting vertex count by up to 80% — with per-vertex ambient occlusion for soft contact shadows, and split into opaque and translucent passes so glass and water sort correctly. Everything draws from a `GL_TEXTURE_2D_ARRAY` through VBOs, with view-frustum culling skipping whatever is off-screen: only chunks that actually hold a mesh are considered, and each column of them is tested as one box first, so a column outside the view is rejected in a single test. Biome tint (grass, foliage and water) rides the vertex colour channel and is composited per texel in the shader, which lets a grass block's side fringe take the biome colour while the dirt behind it keeps its own.

**Resource packs.** Block definitions reference textures by standard Minecraft names rather than numeric atlas coordinates. Drop any standard Minecraft `.zip` resource pack into `textures/external/` (or `assets/textures/external/` in a release build) and the engine resolves `assets/minecraft/textures/block/<name>.png` directly from the archive at startup, cropping vertical animation strips to their top frame, normalizing tile resolutions, and falling back to the base `textures/block/` directory for any tile a pack omits.

**Gameplay.** A physics-driven player with AABB collision, gravity and jumping walks the world, breaks and places blocks through a DDA raycast, and picks materials from a hotbar. An in-game console (`T`) provides `/help`, `/tp`, `/pos`, `/seed`, `/save`, `/list`, `/noclip`, `/biome`, `/debug`, `/profile`, `/guiscale`, `/fillchat` and `/prefab` — the last of which selects a volume of blocks and exports it straight to a JSON prefab file the generator can then use. Modified chunks are serialised to disk with run-length encoding and loaded back seamlessly, so player creations survive.

**Interface.** The HUD, chat and menus are drawn with the vanilla GUI sprites and bitmap font, so a resource pack that replaces them reskins the interface too. Nine-slice sprites scale to any size, and an integer GUI scale (automatic, or set with `/guiscale`) keeps every pixel sharp. `ESC` opens the game menu: back to game, GUI scale, field of view, and save and quit. The world keeps running while it is open. The window's close button also saves and quits.

**Architecture.** Simulation runs on a fixed 20 TPS tick with render interpolation, independent of framerate, while a pool of chunk worker threads (one per usable logical processor minus one, up to 16) generates and meshes chunks in the background, meshing the chunks nearest the player first, and a per-frame budget caps how many finished meshes are uploaded. GLFW and OpenGL are confined to the platform, input and render-backend translation units behind their interfaces; the world, physics, persistence and generation code uses engine-owned math types and knows nothing about the renderer — which keeps the door open for a different graphics backend and for a dedicated-server split later. Chunk meshes live in a paged GPU arena and each render pass is submitted in a handful of multi-draw calls rather than one draw per chunk.

## 🤓 Tech Stack

* **Language:** C17
* **Graphics API:** OpenGL 3.3 Core minimum, with multi-draw indirect on GL 4.3 or `GL_ARB_multi_draw_indirect` (loaded with [GLAD 2](https://github.com/Dav1dde/glad))
* **Windowing & Input:** [GLFW 3.4](https://www.glfw.org/)
* **JSON:** [cJSON 1.7.19](https://github.com/DaveGamble/cJSON)
* **Noise:** [FastNoiseLite 1.1.1](https://github.com/Auburn/FastNoiseLite)
* **Image I/O:** [stb_image & stb_image_write](https://github.com/nothings/stb)
* **Threading:** POSIX threads
* **Build System:** CMake (with FetchContent for zero-install dependency management)
* **Static Analysis:** Clang-Tidy, enforced as a CI gate

## 📚 Documentation

* **[Asset Formats](docs/asset-formats.md)** — the JSON the engine loads at startup: biome definitions with their flora and structure sets, climate tuning, and the block tint, side-overlay and cross-render properties.
* **[Releases](docs/releases.md)** — the nightly build versus versioned releases, what each archive contains, how to cut a release, and what a failed build means.

## 🔧 Getting Started

### Prerequisites

#### 🪟 Windows
[Scoop](https://scoop.sh/) (recommended) to install `gcc`, `cmake` and `ninja`.

#### 🐧 Linux
GCC or Clang, CMake, Ninja, and the X11 development headers GLFW compiles against (`libx11-dev`, `libxrandr-dev`, `libxi-dev`, `libxcursor-dev`, `libxinerama-dev` on Debian/Ubuntu).

---

### Build & Run

Each platform has a script that configures CMake with the Ninja generator, builds, and launches the game:

#### 🪟 Windows

```powershell
./BuildAndRun.ps1
```

#### 🐧 Linux

```bash
./BuildAndRun.sh
```

Or build it manually:

#### 🪟 Windows

```powershell
cmake -S . -B build -G "Ninja" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc
cmake --build build
./build/Itaoca.exe
```

#### 🐧 Linux

```bash
cmake -S . -B build -G "Ninja" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc
cmake --build build
./build/Itaoca
```

### Build options

| Option | Default | What it does |
|---|---|---|
| `CMAKE_BUILD_TYPE` | `Release` | `Release` is `-O3` plus link-time optimization. `Debug` is `-g` with no optimization and no LTO. |
| `ITAOCA_PROFILE` | `ON` | Frame profiler: per-subsystem timings in the F3 overlay and the `/profile` command. `OFF` removes it entirely — no timing calls, no storage, nothing left in the binary. |
| `ITAOCA_SNAPSHOT_VERIFY` | `OFF` | Debug check: compares every cell of every chunk snapshot the mesher takes with the live world lookup, and logs mismatches. Much slower than the meshing it checks. |

`CMAKE_BUILD_TYPE` is defaulted by the project rather than left empty. CMake contributes no optimization flags when it is unset, so an unconfigured tree would compile at GCC's `-O0` default — which for this engine is several times slower and would make any profiling measurement misleading. Building unoptimized is still available, it just has to be asked for:

```bash
cmake -S . -B build -G "Ninja" -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc
```

No `-march` or `-mtune` is set, deliberately. The lowest-end machine this engine targets is an AMD Phenom II (K10), which has SSE3 and SSE4a but not SSSE3 or SSE4.1/4.2 — so a binary built for the common `x86-64-v2` level would fault with an illegal instruction on it, and `-march=native` would bake the build machine's instruction set into a binary meant to run elsewhere. The plain `x86-64` baseline is the target.

### Resource Packs

External Minecraft resource packs (`.zip`) are loaded automatically at startup without extracting them to disk:

1. Place one or more `.zip` resource packs in `textures/external/` (when building from source, CMake syncs them into `build/assets/textures/external/`) or directly in `assets/textures/external/` inside an extracted release archive.
2. When multiple `.zip` archives are present, they are searched in ascending filename order and the first pack containing `assets/minecraft/textures/block/<name>.png` wins. Any texture omitted by the pack falls back to `assets/textures/block/<name>.png`.

### Profiling

With `ITAOCA_PROFILE=ON` (the default), **F3** shows per-subsystem wall-clock timings in microseconds — average, peak and 1% low over a rolling window — alongside the whole-frame total, so the share the subsystems do not account for is visible rather than guessed.

Microseconds rather than milliseconds, and per subsystem rather than one frame total, because FPS is useless as an optimization signal: on a fast machine the entire frame costs a fraction of a millisecond, while the ratio between a subsystem's cost before and after a change holds across machines even when the absolute framerate does not.

For a capture that outlives the window:

```
/profile start     # one CSV row per frame, no length limit
/profile start 10  # same, but stops by itself after 10 s and says so in chat
/profile stop
/profile dump      # snapshot of the rolling window instead
```

Files land next to the executable as `profile_NNN.csv`, never overwriting a previous capture. A timed capture is the one to compare across changes, since every run then covers the same span. `/fillchat [lines]` fills the chat history with identical lines, 20 by default, so a capture with chat open always draws the same text.

### Render tiers

The renderer needs OpenGL 3.3 Core and picks the fastest way the driver offers to submit chunk geometry, logging its choice at startup and showing it on the **F3** overlay:

| Tier | Requires | Submission per render pass |
|---|---|---|
| 2 | GL 4.3 or `GL_ARB_multi_draw_indirect` | one `glMultiDrawElementsIndirect` per 16 MiB mesh block |
| 1 | GL 3.3 | one `glMultiDrawElementsBaseVertex` per mesh block |
| 0 | GL 3.3 | one `glDrawElementsBaseVertex` per chunk, sharing one vertex array per block |

All tiers draw identical pixels. `--gl-tier <0|1|2>` caps the tier — never above what the driver supports — to compare them on one machine or to work around a driver problem.

To measure them on a given machine, one command runs `scripts/bench_tier.mgs` on every tier at render distances 8 and 16 and writes a comparison of upload cost, chunk submission, frame time and present time, plus a check that every tier drew the same pixels:

```bash
python scripts/bench_tiers.py
```

Results land in `automation_out/bench/` (`report.md`, `summary.json`, and per-run screenshots, state dumps and profiler captures). `--binary`, `--render-distance 8,16,32` and `--tiers default,1,0` adjust the run. `--hidden` or `--monitor <N>` keep the runs off the screen or on another monitor (see below); a hidden window skips the desktop compositor, so its `Present` and frame times run several times higher than a visible window's, and only runs made in the same window mode compare. `Chunk submit` and `World draw` are unaffected.

### Load time of two builds

To see whether a change made world loading faster or slower, one command loads the same places with two builds in alternating pairs and reports the change with its 95 % interval:

```bash
python scripts/bench_load.py --base path/to/old/Itaoca.exe --new build/Itaoca.exe --hidden
```

It loads the spawn, a coral reef and a mountain range (`--poses spawn,reef,mtn`) once with each build per round (`--pairs`, 8 by default) and compares the near load time, the generation and meshing cost per call, and the worker CPU time per load. Before each round it waits until five back-to-back 1 s CPU samples are all under 20 % (a busy sample restarts the window, and a busy machine is sampled every 5 s); `--busy-process <NAME>` also waits for a program to close, and `--no-idle-wait` turns the wait off. Load times vary by several percent between runs, so a small change needs 20 pairs or more; the same executable given twice shows the noise of the machine.

Results land in a new folder under `automation_out/bench_load/` (`report.md`, `summary.json`, and every run's log, state dump and profiler capture). `--analyse <FOLDER>` recomputes the report without running the game, also after a run stopped with Ctrl+C. A run that crashes or times out is reported, its pair is left out and the exit code is 1.

### Standard gates

Before a change is committed, one command runs the standard checks against a build of the commit it starts from:

```bash
python scripts/run_gates.py --base path/to/base/build --golden automation_out/golden_c25 --hidden
```

`--base` and `--new` (default `build`) are build folders holding `Itaoca.exe`, `ItaocaServer.exe` and `assets/`. It runs the server self-tests of both builds side by side (worldgen and LOD at three seeds, sky light, noise, persistence, protocol, load volumes and prefab) and requires the same exit codes, the same logs once timing values are masked and a PASS line from every test that exits with 0; at the same time it runs `clang-tidy` on the C files changed against `HEAD` (`--since <ref>` or `--files` to choose), including the `.c` files that include a changed header, and fails on any warning. Then, after one idle machine wait, it runs the golden suite at R8 and R16 against `--golden`, four of its scenarios again at OpenGL 3.3, where there is no LOD, and the plain suite at R16, one after another; when the self-tests ran in the same command, the suites are passed `--skip-server` and do not repeat them. The golden runs leave out the `lod_edge` scenario, since they turn the synthetic LOD off; in the plain suite it fails when LOD is not active. Every step runs even after a failure (`--fail-fast` stops early, `--steps` runs a subset), and the summary lists each step's status, its time and the log of each failure. Self-test failures that also fail on `master` are listed by name, seed and messages in `KNOWN_FAILURES` and show as `KNOWN FAIL`; the command fails if one changes its messages, starts passing, or fails differently on the two builds. Logs land in a new folder under the system temp folder (`--out-root` to choose). The exit code is 0 when every step passed and 1 otherwise.

The suite steps run `scripts/run_regression.py`, which can also be run on its own; its `--skip <scenario>` option leaves a scripted scenario out, `--only <scenario>` runs no other, and both may be repeated (the Linux CI skips `lod_edge`, and runs the self-tests of the server at the regression seed before the suite).

### Game flags

`--help` (or `-h`) prints the launch flags and exits. Besides those in the sections below:

| Flag | Values | Effect |
|---|---|---|
| `--seed <N>` | unsigned 64-bit integer | Seed of a new world; a saved world keeps its own. A script run, which saves nothing, uses it in place of its fixed default seed. |
| `--render-distance <N>` | `2` .. `128` chunks | Initial render distance of the full-detail chunks. Default `8`, or `32` in an interactive run on a device that draws LOD. |
| `--gl-max <V>` | `3.3`, `4.3` | Caps the OpenGL version that is requested and used, applied before `--gl-tier`. |

The LOD (level of detail) terrain beyond the render distance needs OpenGL 4.3:

| Flag | Default / Values | Effect |
|---|---|---|
| `--lod <on\|off>` | `on` | `off` never creates the LOD store or its GPU resources. |
| `--lod-distance <N>` | `512` (`32` .. `2048`) | Distance in chunks out to which the LOD is generated and drawn. |
| `--lod-quality <V>` | `medium` (`low`, `medium`, `high`) | How far out each LOD detail level is kept. |
| `--lod-gen <on\|off>` | `on` | `off` generates no synthetic terrain: the LOD holds only what loaded chunks brought. |
| `--lod-fog <on\|off>` | `on` | Fog at the edge of the LOD. |
| `--lod-fog-end <N>` | follows `--lod-distance` (`64` .. `65536`) | Distance in blocks where the fog reaches the sky colour. |
| `--lod-cache <on\|off>` | `on` | LOD disk cache, used together with the synthetic terrain. |
| `--lod-cache-dir <path>` | the `lod/` folder of the save | Puts the cache elsewhere, and turns it on for read-only (script) runs too. |
| `--lod-arena-mb <N>` | `512` (`4` .. `2048`) | Ceiling in MB of the LOD vertex memory on the GPU. |
| `--lod-cull <on\|off>` | `on` | `off` makes the GPU culling keep every section, for pixel comparisons; it also turns Hi-Z off. |
| `--lod-hiz <on\|off>` | `on` | Hi-Z occlusion culling of the LOD. |
| `--lod-indirect-count <on\|off>` | `on` | `off` takes the path for drivers without `ARB_indirect_parameters`, for testing. |
| `--lod-reversed-z <on\|off>` | `on` | Reversed depth range for the LOD where the driver allows it. |

### Low-spec simulation

Launch flags constrain the process to approximate weaker hardware in a repeatable, per-run way, and can be combined in any order with the optional `<width> <height>` window size:

```powershell
./build/Itaoca.exe 1280 720 --workers 2 --cores 2 --cpu-slowdown 3 --ram-limit 512
```

| Flag | Range | Effect |
|---|---|---|
| `--workers <N>` | `1` .. `16` (`CHUNK_WORKER_MAX_THREADS`) | Spawn `N` chunk worker threads instead of the default (usable logical processors minus one, so `--cores` lowers it too). |
| `--cores <N>` | `>= 1` (clamped to physical cores) | Pin the process to one logical processor on each of the first `N` physical cores so SMT siblings are not counted as separate cores. |
| `--cpu-slowdown <K>` | `1.0` .. `16.0` | Busy-wait at the end of every CPU-bound profiler scope until `K` times its measured wall duration has elapsed, recording the stretched duration. Requires `ITAOCA_PROFILE=ON`. |
| `--ram-limit <MB>` | `>= 1` (MB) | Cap process memory through the OS (a Job Object commit limit on Windows, `RLIMIT_DATA` on Linux) before the world is allocated. |

Every active flag is logged at startup with its applied value and displayed on the **F3** overlay (`SIM: workers 2 cores 2 cpu x3.0 ram 512 MB`), so screenshots and captures taken under simulation are never mistaken for unconstrained runs. On exit, the engine logs the peak process memory (`committed` on Windows, `resident` on Linux) whether or not `--ram-limit` was set.

**Limitations:**
* `--cpu-slowdown` is a uniform wall-clock multiplier on profiled CPU-bound scopes (`Present` is excluded). It does not simulate GPU performance, cache size, memory latency, IPC differences, or OS paging, and work outside a profiler scope runs at full speed.
* Neither `--cores` nor `--cpu-slowdown` simulates the target hardware's instruction set (catching accidental SSSE3/SSE4 instructions requires building for baseline `x86-64` or running under an instruction-set emulator).
* Windows reports and caps **committed** memory, while Linux reports **resident** peak (`ru_maxrss`) and caps the data segment (`RLIMIT_DATA`), so the two numbers measure different quantities.

### Script automation

A plain-text scenario script (`--script`) drives the game inside the normal frame loop, captures screenshots and JSON state dumps, and exits on its own so runs and benchmarks can be repeated unattended:

```powershell
./build/Itaoca.exe --script scripts/spawn_overview.mgs --script-out automation_out --script-timeout 120
```

| Flag | Default / Range | Effect |
|---|---|---|
| `--script <file>` | — | Parse `<file>` before opening the window and run it in script mode. |
| `--script-out <dir>` | `automation_out` | Directory where `run.log`, `<name>.png` and `<name>.json` are written (created if missing). |
| `--script-timeout <seconds>` | `120` (`1` .. `3600`) | Watchdog wall-clock limit for the entire run. |
| `--hidden` | off | Open an invisible window that never takes keyboard focus. Rendering and screenshots are unchanged; implies windowed. |
| `--monitor <N>` | primary (`1` .. `16`) | Centre the window on monitor `N` (1-based, clamped to the monitors connected) without taking keyboard focus. |

Script mode opens a `1280x720` window (unless `<width> <height>` is given on the command line), never starts fullscreen, leaves the cursor uncaptured, and ignores physical keyboard and mouse input so moving the mouse cannot perturb the run. The world is switched to **read-only** for the duration of the run — chunk eviction, `/save` and shutdown saves are skipped, leaving `world/` untouched.

The entire script is parsed before the window, OpenGL context or worker threads are created (`#` starts a comment, blank lines are ignored, one statement per line):

| Statement | Effect |
|---|---|
| `/...` | Any chat command, dispatched verbatim (`/tp 0 90 0`, `/debug wireframe 1`, `/profile start 10`). |
| `wait loaded` | Blocks until all chunks within the render distance are generated, meshed and uploaded for 8 consecutive frames. |
| `wait near <N>` | Blocks until every chunk within `N` chunks of the player is generated and meshed — the first view after a teleport, without waiting for the whole render distance. |
| `wait ticks <N>` / `wait frames <N>` | Blocks for `N` simulation ticks (20 TPS) or `N` rendered frames. |
| `wait profile` | Blocks until a timed `/profile start <seconds>` capture has stopped by itself — the one wall-clock wait, for recording a fixed span of real time. |
| `look <yaw> <pitch>` | Sets the active camera aim in degrees (`yaw 0` faces `+Z`, pitch clamped like mouse look). |
| `hold <forward\|back\|left\|right\|ascend\|descend> <ticks>` | Holds a movement axis for `N` ticks through the standard `PlayerInput` path (non-blocking; holds can overlap). |
| `press <jump\|break\|place>` | Latches an action edge for the next simulation tick. |
| `hotbar <1-9>` | Selects hotbar slot `1` .. `9`. |
| `inventory open` / `inventory close` | Opens or closes the creative inventory. |
| `inventory tab <building\|colored\|natural>` | Selects an inventory tab (scroll resets to the top). |
| `inventory scroll <rows>` | Scrolls the catalog by a signed number of rows, clamped to the tab. |
| `inventory hover <n\|off>` | Places a synthetic pointer over the `n`-th visible catalog entry (1-based), showing its highlight and tooltip. |
| `inventory pick <n>` | Picks the `n`-th visible catalog entry onto the cursor. |
| `inventory put <1-9>` | Puts the carried block into that hotbar slot; the edit reaches the player through `PlayerInput` on the next tick. |
| `screenshot <name>` | Captures the finished frame (UI included) to `<out>/<name>.png`. |
| `state <name>` | Writes player (including hotbar contents), camera, whether the eye is in water (`render.medium`), targeted block, chunk-load counts, inventory state, settled flag and profiler statistics to `<out>/<name>.json`: per scope, over the profiler window, `averageUs`, `maxUs`, `onePercentLowUs` and `entries`, the number of times the scope opened (`frame` has no `entries`). |
| `quit` | Ends the run with exit code `0` (reaching end of file is equivalent). |

Output `<name>` arguments are restricted to `[A-Za-z0-9_-]`. Every executed statement, every chat command response line, and the final run status are recorded in `<out>/run.log`.

**Exit codes:**
* `0` — Script reached `quit` or end of file.
* `1` — Engine startup failure.
* `2` — Script could not be read or parsed, or a statement failed at runtime (unknown `/` command, inventory statement that cannot apply, capture or file write failure).
* `3` — `--script-timeout` elapsed before the script finished (the blocking line is logged in `run.log`).

See [`scripts/spawn_overview.mgs`](scripts/spawn_overview.mgs) for a ready-to-run example.

### ❗Known Issues/Limitations
* **WSL Compatibility:** The cursor might not be disabled as expected when running this project on Windows Subsystem for Linux (WSL).

## 🤝 Credits & Acknowledgments

This project is made possible thanks to these amazing open-source projects, artists, and research work:

### Open-Source Libraries

* **[GLFW](https://github.com/glfw/glfw)** - Window, OpenGL context and input.
    * *License:* [zlib/libpng](https://github.com/glfw/glfw/blob/master/LICENSE.md)
* **[GLAD 2](https://github.com/Dav1dde/glad)** - Generated OpenGL loader (see [`src/third_party/glad/GENERATED.md`](src/third_party/glad/GENERATED.md)).
    * *License:* WTFPL or CC0-1.0 for the generated loader; Apache-2.0 for `khrplatform.h` and the Khronos specification it is built from.
* **[raylib](https://github.com/raysan5/raylib)** - The engine's original framework; the renderer's matrix helpers (`src/render/gl_math.h`) are ported from it so images stayed identical through the switch.
    * *License:* [zlib/libpng](https://github.com/raysan5/raylib/blob/master/LICENSE)
* **[cJSON](https://github.com/DaveGamble/cJSON)** - Ultralightweight JSON parser in ANSI C.
    * *License:* [MIT](https://github.com/DaveGamble/cJSON/blob/master/LICENSE)
* **[FastNoiseLite](https://github.com/Auburn/FastNoiseLite)** - Portable single-header noise library (OpenSimplex2, fractals, domain warp), used for terrain and climate fields.
    * *License:* [MIT](https://github.com/Auburn/FastNoiseLite/blob/master/LICENSE)
* **[stb_image & stb_image_write](https://github.com/nothings/stb)** - Single-file C image loader and PNG writer, used for renderer-independent PNG decoding, resource pack inflation and frame capture.
    * *License:* Public Domain / MIT (Dual-licensed)

### Art, Textures & Fonts

* **[Pixel Perfection Legacy](https://modrinth.com/resourcepack/pixel-perfection-legacy)** - Base block, GUI and widget textures.
    * *Original pack:* **Pixel Perfection** by **XSSheep**
    * *Maintenance & legacy continuation:* **Nova_Wostra**, with contributions from **freejusticehere** and **HexaBlu**.
    * *License:* [CC BY-SA 4.0](https://creativecommons.org/licenses/by-sa/4.0/). See [`textures/CREDITS.md`](textures/CREDITS.md) for full details.
* **[GNU Unifont](https://unifoundry.com/unifont/)** - Bitmap font glyphs for extended Unicode text rendering.
    * *Author:* Roman Czyborra / Unifoundry
    * *License:* [SIL Open Font License 1.1 / GPLv2+ with Font Exception](https://unifoundry.com/unifont/)

### Algorithms & Research

* **Greedy Meshing & Vertex Ambient Occlusion** - Conceptual foundation and voxel ambient occlusion techniques by **Mikola Lysenko** ([0fps.net](https://0fps.net/)).
* **Fast Voxel Traversal Algorithm (DDA)** - Raycasting traversal technique by **John Amanatides & Andrew Woo (1987)** (*"A Fast Voxel Traversal Algorithm for Ray Tracing"*).

Special thanks to **Ramon Santamaria (@raysan5)** for creating raylib, which this engine was built on until its native OpenGL backend, and the community for the continuous support.
