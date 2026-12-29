# Debug features (not in release UI yet)

**Last updated:** 2026-12-29

This file lists debug toggles implemented in code but **not yet exposed** in a
debug menu screen. When that screen is built, wire the controls listed below.

---

## Instant liquid cascade

| | |
|---|---|
| **API** | `GridData::SetDebugInstantLiquid(bool)` / `IsDebugInstantLiquid()` |
| **Default** | `false` (release / binary cadence) |
| **Where** | `include/GridData.h`, `src/GridData.cpp` (`UpdateWater`, `SetState`) |

### Behaviour

- **Off (default):** water/lava advance **one hop per `waterPeriod_` (200 ms)**.
  Each deadline processes every cell that already had `0x4000` at scan start.
  `SpreadWater` / `SpreadLava` only mark neighbours for the **next** deadline.
  Matches Exploration Lite 1.3.3 + kiloblocks `liquidInterval_ = 200`.

- **On:** same-tick **wake-queue cascade**. Any `SetState` that raises `0x4000`
  during `UpdateWater` is processed again in the same deadline, so a flood can
  resolve in one tick (debug / QA convenience).

### Future debug menu

1. Add a debug panel (e.g. `menu_debug` / `debug_ui` from `start.scene` or a
   dedicated `assets/ui/debug.txt`).
2. Toggle control → call:
   ```cpp
   game.GetGrid().SetDebugInstantLiquid(enabled);
   ```
   (`Game` already owns `grid_`; expose a thin `Game::SetDebugInstantLiquid` if
   the UI message path should not touch `GridData` directly.)
3. Optional: persist in a local debug prefs file (not `game.dat` / EXPS).
4. Label suggestion: **"Instant liquids"** / **"Мгновенные жидкости"**.

### Do not

- Ship with `debugInstantLiquid_ = true` by default.
- Tie this flag to graphics quality or other player-facing settings.

---

## Related constants (not toggles)

| Symbol | Value | Role |
|--------|-------|------|
| `GridData::waterPeriod_` | 200 | Binary `+0x2d4` / kiloblocks `liquidInterval_` |
| Lava long tick | `waterPeriod_ * 8` | Binary long deadline / kiloblocks lava |
| `TickWater(..., maxSteps)` | 8192 soft cap | Process full active set; not a throttle |
