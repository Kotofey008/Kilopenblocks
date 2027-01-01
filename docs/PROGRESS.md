# Progress — Kilopenblocks (ExplorationLite_RE)

**Last updated:** 2026-12-29 (liquid cadence + debug instant cascade)  
**Baseline:** Exploration Lite 1.3.3 (`libExplorationLite.so`) + cross-checks vs Kiloblocks 2.0 reconstruction  
**Target package:** `ir.explorationbase.Kilopenblocks` (configurable via `APP_ID`)

This file is the single source of truth for implementation status. Prefer updating it with the code, not the README.

---

## Snapshot

The project is a **playable Android NativeActivity reimplementation** of Exploration Lite 1.3.3: world gen, streaming large worlds, meshing, lighting, liquids, player/fly, place/break/activate, multi-slot saves (EXPS/EXP1), HUD/menus, and GitHub Actions APK packaging (x32 / x64 / universal).

Not a line-for-line binary clone everywhere — several systems are binary-aligned where recovered; a few intentional deviations are documented in source comments.

| Area | Status |
|------|--------|
| Core loop (android_main → GLApplication → Game) | Done |
| World gen + trees | Done (binary-aligned TreeBuilder) |
| Streaming / draw distance | Done (resident window + bias; canonical WorldToCell/CellToWorld API 2027-01-01) |
| Meshing (BMT models, water, leaves) | Done (major cases) |
| Lighting (sky + block, materials opacity) | Done (2026-12-16: L>0 additive LUT fix) |
| Liquids (water/lava sim + anim) | Done (rewritten from binary + 2.0 cross-check) |
| Player / camera / fly / swim | Done |
| Place / break / activate / cursor | Done (deferred action queue) |
| Save / load (EXPS header + EXP1 columns) | Done |
| UI / HUD / world select / start screen | Done (functional) |
| Localization (`assets/loc`) | Done |
| Android identity + multi-ABI CI APKs | Done |
| Desktop host / non-Android ports | Not a current deliverable |
| 1:1 audio / particles / all edge BMT cases | Partial / open |

---

## Implemented systems

### Platform & packaging
- NativeActivity entry (`android_main`), GL ES 1.x path, immersive `ELNativeActivity` (Java package fixed at `ir.explorationbase.Kilopenblocks`).
- App identity: `scripts/apply_app_identity.sh` + `config/app_identity.defaults` → `ir.explorationbase.<APP_ID>`, `lib<NATIVE_LIB_NAME>.so`, display name.
- CI (`.github/workflows/android.yml`): per-ABI best-effort `ndk-build`, then **x32 / x64 / universal** signed APKs; artifacts are **APK-only**; job fails only if zero APKs produced. Signing via repo secrets or ephemeral debug keystore.

### World & storage
- `GridData`: type[] + state[] cells, region stride 0xa4, XZ dirty tracking, neighbour marks gated like binary.
- Generators: Earth (trees/flowers/water), Flat, Test; `Noise` (Perlin-style + shuffle); trees (`TreeBuilder` height/canopy/wood variants binary-aligned).
- Streaming: `SetView` sliding resident window, deferred `ProcessStreaming`, on-demand column generate+save when logical world > resident; seed in EXPS header.
- Draw-distance resize preserves logical bounds and reloads/generates columns (no wipe of outer world).
- Saves: EXPS header (pose, seed, settings); EXP1 column store; `SaveWorld` on menu/pause/list transitions so edits persist.

### Rendering
- Region mesher: face-culled solids, BMT dispatch (cross, torch, ladder, slab/stairs/fence/door/lamp/gate/trapdoor), water liquid mesh (corner heights, dual YP, blend).
- Texture atlas `blocks.png`, per-face UVs from materials; palette icons for special BMTs.
- SkyBox (time of day, sun/moon), clouds, HUD ortho overlay.
- Cursor: selection AABB lines; crosshair from `TracePoint` each frame.
- Face enum aligned to binary (0=XP … 5=ZN); DDA + collision boxes for hit face.

### Lighting
- Sky + block channels; `GetFaceLight` mode map from face; material opacity via MBI (not FTL); day/night marks loaded columns dirty; torch/active torch emit + BFS propagate.

### Liquids
- Type-0 + liquid **state** bits (not “type==5 only”); source / flow / dry rules from binary `UpdateOneWaterState`; FTW/flowFlags waterlogging; lava separate tick/anim (`TextureEffects` + palette, not UV scroll).
- **Cadence (default):** `waterPeriod_ = 200` ms (binary `+0x2d4` / kiloblocks `liquidInterval_`); one hop per deadline; hierarchical `aux4000*` scan of full dirty set (no maxSteps=200 starvation).
- **Debug:** `GridData::SetDebugInstantLiquid(true)` enables same-tick wake-queue cascade (instant flood). Not in UI yet — wire from future debug screen; see `docs/DEBUG.md`.
- Mesh and sim cooperate on seam dirty marks when the streaming window shifts.

### Player & input
- Fixed 0.02 s physics substeps (real frame dt from clock); move/step from binary StepSlideMove semantics (no mid-air `vy=0` levitation).
- Walk / swim / fly kinematics (fly axes + jump+W/S vertical); multi-AABB collision for non-full blocks; ladder.
- Deferred place/break/activate queue + hold-repeat; OperationTime intentionally capped (~180 ms) for snappier taps (documented deviation).
- Trace skips water for break target; place can replace water; activate toggles doors/lamps/gates/etc.

### UI
- Scene-driven panels from `start.scene` / `assets/ui/*.txt`; start screen → select/new terrain; force world select on cold start; resume after GL context loss preserves visibility + reloads textures/fonts.
- Palette pages, metrics (Phone/SmallTablet/Tablet), localization CSV, font (UTF-8, 4-bit PNG).

---

## Known limitations / open

- **Chunk ring / PosMod**: resident window uses origin + bias PosMod; canonical `WorldToCell`/`CellToWorld`/`CoordToIndex` (2027-01-01). Resize/Store no longer use bare linear index (bias-aware). Full kiloblocks `ChunkColumn` meta + SetWindow still open; `PROGRESS` “linear memmove only” is outdated.
- **Legacy `armeabi`**: not in NDK r25c; CI attempts and skips. x32 APK uses `armeabi-v7a` + `x86`.
- **Binary parity gaps** (low priority unless gameplay breaks): some NeedFace jump-table edge cases, full column-map comments in older RE notes, rare BMT geometry edge cases, Lite upsell/`market://` flow not productized.
- **Desktop**: no first-class Win32/Linux host target in this tree (Android-first).
- **Audio / particles / advanced UI chrome**: not a focus; basic HUD/menus only.

Intentional deviations (see source): OperationTime cap; dual-channel light queue flavor; greedy mesher historically used then constrained — current path is face-culled region mesh with binary-oriented BMT rules.

---

## Layout (code)

| Path | Role |
|------|------|
| `include/` `src/` | Engine + game (~27 translation units) |
| `jni/` | `Android.mk` / `Application.mk` / generated `AppIdentity.mk` |
| `java/ir/explorationbase/Kilopenblocks/` | Fixed `ELNativeActivity` |
| `assets/` | Scenes, UI, textures, loc (open remake) |
| `scripts/apply_app_identity.sh` | Package / lib / label |
| `.github/workflows/android.yml` | Multi-APK CI |

Build details: [`BUILD.md`](../BUILD.md).

---

## Recent history (condensed)

| When | Theme |
|------|--------|
| 2026-11 | Materials, NeedFace/AddBlockFace recovery, HUD/UI panels, water lag & dirty-region fixes |
| 2026-11 late | Region XZ dirty, liquid type0+state, face enum, deferred actions, fly, trees |
| 2026-12 | Lighting/materials day, full liquid rewrite + anim, SetView streaming, world gen on demand, draw-distance resize, pose/edit persist, BMT/leaves, UI start/resume, waterlog, timestep, slab/stairs/gate/palette fixes |
| 2026-12-13 | Package id `ir.explorationbase.<APP_ID>`; CI x32/x64/universal APK-only artifacts |

Older dated `docs/FIX_*.md` / audit dumps were removed as stale; behaviour above is what the tree implements now.
