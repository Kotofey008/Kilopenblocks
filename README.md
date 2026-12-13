# Kilopenblocks

> Open-source reimplementation of **Kiloblocks** (ex. *Exploration*), based on Exploration v1.3.3.

**Kilopenblocks** is a native multiplatform C++ reimplementation of Exploration Lite 1.3.3
(`ir.explorationbase.Kilopenblocks` by default; original package was
`com.explorationbase.ExplorationLite` / `libExplorationLite.so`) through reverse engineering (Rizin & Ghidra) and rebuilt as readable,
maintainable source code.

Original version string: `Exploration Lite 1.3.3 (c) Andrzej Chomiak`.

<!-- ============================================================
     STABLE ZONE — content below rarely changes.
     Only touch this if the project's identity, layout, or build
     pipeline actually changes. Routine code fixes and new features
     do NOT require editing this file.
     ============================================================ -->

## Status

The project is in active development. The core engine (world generation,
rendering, lighting, player, saving/loading and etc.) is implemented; the current,
line-by-line implementation status is tracked in [`docs/PROGRESS.md`](docs/PROGRESS.md)
— that file is the single source of truth for what works and what doesn't,
so it is updated alongside the code, not this README.

## Features

Implemented as game systems (current details and edge cases live in `docs/PROGRESS.md`):

- **World** — procedural terrain generation (Earth, Shore, Flat and Test generators), trees, block storage with type + state cells.
- **Rendering** — chunk meshing with greedy geometry, texture atlas with per-face UVs, sky / clouds / sun & moon with time of day.
- **Lighting** — sky and block light propagation, light sources.
- **Gameplay** — player movement and camera, block breaking and placing, liquid spreading, block states modification.
- **Persistence** — original world save format (EXPS).
- **UI / HUD** — block palette selection, on-screen controls.

<!-- ============================================================
     END OF STABLE ZONE
     ============================================================ -->

## App ID

Android package defaults to `ir.explorationbase.Kilopenblocks`. Override with `APP_ID` via `scripts/apply_app_identity.sh` or GitHub Actions env / workflow_dispatch inputs. See [`BUILD.md`](BUILD.md).

## Building

The full, up-to-date build instructions (local NDK build and APK packaging steps)
live in [`BUILD.md`](BUILD.md). Build via GitHub Actions is also available:
the *Build Kilopenblocks APK* workflow runs on push to `main` and publishes
the debug APK as a workflow artifact.

Quick native library build (requires Android NDK r21+ and Android SDK platform 19+):

```sh
ndk-build -C jni NDK_PROJECT_PATH=. \
    APP_BUILD_SCRIPT=jni/Android.mk \
    NDK_APPLICATION_MK=jni/Application.mk
```

## Project layout

| Path        | Contents                                            |
|-------------|-----------------------------------------------------|
| `include/`  | Public headers                                      |
| `src/`      | Implementation (engine systems, game logic)         |
| `jni/`      | Android build scripts: `Android.mk`, `Application.mk` |
| `assets/`   | Scenes, textures, font, UI assets (open-source remake) |
| `res/`      | Android resources                                   |
| `docs/`     | `PROGRESS.md` and reverse-engineering analysis notes |

## Controls (touch)

| Input (Mobile)   | Input (Desktop) | Action                  |
|------------------|-----------------|-------------------------|
| On-screen arrows | "WASD"          | Move                    |
| Drag the screen  | Mouse           | Look                    |
| "Delete"         | LMB             | Break block             |
| "Add"            | RMB             | Place selected block    |
| "Menu ▶"        | "E"             | Inventory Menu          |

## Documentation

- [`BUILD.md`](BUILD.md) — how to build the native library and package the APK.
- [`docs/PROGRESS.md`](docs/PROGRESS.md) — implementation status, what is done and what is next.
- `docs/` also contains reverse-engineering notes on the original binary (fully Ai-generated).

## Contributing

PRs and issue reports are welcome. When implementing or fixing a system,
please update `docs/PROGRESS.md` together with the code — the README itself
does not need to change for routine development.

## License / credit

Reverse engineering is done for interoperability and preservation purposes.

- Original game **Exploration (Lite), Kiloblocks (Lite)** © Andrzej Chomiak.
- Shore generator and liquids animations were implemented with the help of [`thebadinteger's kiloblocks reconstruction`](https://github.com/thebadinteger/kiloblocks).
- This project is an independent reimplementation; it does not distribute
  any original code or assets taken from the binary, and it is not affiliated
  with the original author.
- All assets in `assets/` folder are open to use under Apache 2.0 license. 

## DISCLAIMER

**NOT AFFILATED WITH OR ENDORSED BY Andrzej Chomiak AND/OR Render To Texture.**

**Not an official Minecraft product. We are in no way affiliated with or endorsed by Mojang Synergies AB, Microsoft Corporation or other rightsholders.**