# Kilopenblocks

> Open-source reimplementation of **Kiloblocks** (ex. *Exploration*), based on Exploration v1.3.3.

**Kilopenblocks** is a native Android C++ reimplementation of Exploration Lite 1.3.3
(`ir.explorationbase.Kilopenblocks` by default; original package was
`com.explorationbase.ExplorationLite` / `libExplorationLite.so`), recovered from the
original binary (Rizin & Ghidra) and rewritten as readable source.

Original version string: `Exploration Lite 1.3.3 (c) Andrzej Chomiak`.

<!-- ============================================================
     STABLE ZONE — identity / high-level features.
     Day-to-day status lives in docs/PROGRESS.md only.
     ============================================================ -->

## Status

Active development. Core gameplay loop (generation, streaming, mesh, light, liquids,
player, saves, HUD/menus) runs on device. Detailed “what works / what’s open” is only in
[`docs/PROGRESS.md`](docs/PROGRESS.md) — update that file with the code, not this README.

## Features

- **World** — Earth / Flat / Test generators, trees, type+state cells, streaming large worlds
- **Rendering** — region meshing (including non-cube BMT models), atlas UVs, sky / clouds / sun & moon
- **Lighting** — sky + block light, torches, day/night
- **Gameplay** — move / fly / swim, place / break / activate, liquid flow
- **Persistence** — EXPS header + EXP1 column saves, multi-slot world list
- **UI** — start screen, terrain select, HUD, palette, localization

<!-- ============================================================
     END OF STABLE ZONE
     ============================================================ -->

## Building

Full packaging notes (identity knobs, secrets, local `aapt` example): **[`BUILD.md`](BUILD.md)**.

### Requirements

- Android NDK **r21+** (CI uses **r25c**)
- Android SDK: platform **19+** (28 used for packaging), build-tools with `aapt` / `zipalign` / `apksigner`
- JDK 8+ (for `ELNativeActivity`)

### App identity

Default application id: **`ir.explorationbase.Kilopenblocks`**.

```bash
cd ExplorationLite_RE   # or repo root if the tree is the root

# Optional override (also available as GitHub Actions env / workflow_dispatch inputs)
APP_ID=Kilopenblocks \
APP_DISPLAY_NAME=Kilopenblocks \
bash scripts/apply_app_identity.sh
```

| Variable | Effect |
|----------|--------|
| `APP_ID` | `package=ir.explorationbase.<APP_ID>` |
| `NATIVE_LIB_NAME` | `lib<name>.so` + manifest `lib_name` (defaults to `APP_ID`) |
| `APP_DISPLAY_NAME` | launcher label |

Java activity package stays **`ir.explorationbase.Kilopenblocks`** (change only by hand).

### Native library (local)

```bash
ndk-build -C jni \
  NDK_PROJECT_PATH=$PWD \
  APP_BUILD_SCRIPT=$PWD/jni/Android.mk \
  NDK_APPLICATION_MK=$PWD/jni/Application.mk
# → libs/<abi>/libKilopenblocks.so
```

Default `APP_ABI` in `jni/Application.mk`: `armeabi-v7a arm64-v8a x86 x86_64`.
Override on the command line if needed (`APP_ABI=armeabi-v7a`).

### APK via GitHub Actions

Workflow: [`.github/workflows/android.yml`](.github/workflows/android.yml) (*Build Kilopenblocks APK*).

On push / PR / `workflow_dispatch` it:

1. Applies app identity  
2. Builds each ABI best-effort (`armeabi-v7a`, `armeabi` if available, `x86`, `arm64-v8a`, `x86_64`)  
3. Packages **up to three signed APKs** and uploads **APK-only** artifacts:

| Artifact | ABIs (when present) |
|----------|---------------------|
| `*-android-x32` | `armeabi-v7a`, `armeabi`, `x86` |
| `*-android-x64` | `arm64-v8a`, `x86_64` |
| `*-android-universal` | all that built |

If one variant fails, the others still upload. The job fails only when **no** APK was produced.

Signing: repository secrets (`ANDROID_KEYSTORE_*`) or an ephemeral debug keystore. See [`BUILD.md`](BUILD.md).

### Manual APK (sketch)

After `ndk-build` and `apply_app_identity.sh`: compile `java/`, `aapt package` with `AndroidManifest.xml` + `res` + `assets`, add `classes.dex` and uncompressed `lib/<abi>/*.so`, `zipalign`, `apksigner`. Step-by-step copy-paste lives in [`BUILD.md`](BUILD.md).

## Project layout

| Path | Contents |
|------|----------|
| `include/` `src/` | Engine and game logic |
| `jni/` | `Android.mk`, `Application.mk`, generated `AppIdentity.mk` |
| `java/` | `ELNativeActivity` (fixed package) |
| `assets/` | Scenes, UI, textures, localization |
| `res/` | Android resources / icons |
| `scripts/` | `apply_app_identity.sh` |
| `config/` | Identity defaults |
| `docs/PROGRESS.md` | Implementation status |
| `BUILD.md` | Build and CI details |

## Controls

| Mobile | Desktop | Action |
|--------|---------|--------|
| On-screen stick / pad | WASD | Move |
| Drag | Mouse | Look |
| Delete | LMB | Break |
| Add | RMB | Place |
| Menu | E | Inventory / activate flows |

## Documentation

- [`docs/PROGRESS.md`](docs/PROGRESS.md) — what is implemented and what is still open  
- [`BUILD.md`](BUILD.md) — local NDK, identity, secrets, APK packaging  

## Contributing

PRs and issues welcome. When you change behaviour or finish a system, update
`docs/PROGRESS.md` in the same change.

## License / credit

Reverse engineering is for interoperability and preservation.

- Original **Exploration (Lite)** / **Kiloblocks (Lite)** © Andrzej Chomiak  
- Shore generator and liquid animation ideas cross-checked against
  [thebadinteger’s kiloblocks reconstruction](https://gitlab.com/badinteger/kiloblocks)  
- Independent reimplementation: no original binary code or proprietary assets redistributed;
  not affiliated with the original author  
- Files under `assets/` are available under the **Apache 2.0** license  

## DISCLAIMER

**NOT AFFILIATED WITH OR ENDORSED BY Andrzej Chomiak AND/OR Render To Texture.**

**Not an official Minecraft product. Not affiliated with or endorsed by Mojang Synergies AB,
Microsoft Corporation, or other rightsholders.**
