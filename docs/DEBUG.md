# Debug features (not in release UI yet)

**Last updated:** 2026-12-31

This file lists debug toggles implemented in code but **not yet exposed** in a
debug menu screen. When that screen is built, wire the controls listed below.
Some items are **spec only** (API / UI not implemented yet).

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

## Crazy worlds (world size slider range)

| | |
|---|---|
| **Status** | **Spec only** — not implemented; wire when debug screen exists |
| **Suggested API** | e.g. `Game::SetDebugCrazyWorlds(bool)` / `IsDebugCrazyWorlds()` |
| **Default** | `false` (release ranges unchanged) |
| **UI** | Future debug panel toggle, e.g. **"Crazy worlds"** / **"Безумные миры"** |

### Purpose

Allow **New Terrain → More…** world-size control to reach far beyond the stock
Exploration Lite menu table (128…4096), while staying inside the **valid
`EncodeWorldPos` window** so chunk save/load/gen keys do not collide.

Hard technical XZ limit (16-bit region key, `region = block >> 4`):

- block X/Z ≈ **[−524288 … +524287]**
- max side length in that window ≈ **1048576**

Product ceiling for this toggle: **524288** on XZ (half-extent-style max side
from the user request), not the absolute key edge.

### Behaviour

- **Off (default):** New Terrain size slider / table stays as today —
  **128 … 4096** (existing `s_WorldSizes*` / UI labels). Height rules unchanged
  from current release (stock table Y, e.g. 64/128 by platform table).

- **On:**
  - World **size** range for the More… slider becomes **4096 … 524288**
    (replace or extend the active table when the flag is set; do not leave
    128…4096 as the only options while the flag is on).
  - **Max height (Y)** for those worlds: **384**
  - **Min height / world Y origin bound** for those worlds: **−64**
    (align with scene-style vertical pad / clamp semantics already documented
    for `WorldSizeMin.y`; exact application = logical Y extent and/or origin
    when building the world in `Play`, not a second EncodeWorldPos axis).

When the flag is turned **off** again, size and height limits must snap back to
the **previous release behaviour** (128…4096 and stock Y), including any UI
labels on the More… screen.

### Implementation notes (when coding)

1. Debug menu toggle → set the flag (prefer `Game`-level, same pattern as
   instant liquids).
2. `UpdateTerrainSize` / world-size table selection / More… slider bounds must
   **read the flag** every time the panel is shown or the slider is built — not
   only at process start.
3. Persist only in **local debug prefs** (not EXPS / `game.dat`), optional.
4. EXPS header still stores integer min/max/sizeY; large worlds remain loadable
   by clients that accept those bounds, subject to key limits above.
5. Do **not** allow a slider max **> 524288** under this toggle without a new
   chunk-key scheme.

### Do not

- Enable by default in release builds.
- Expose as a normal graphics/game option next to draw distance.
- Raise max past **524288** XZ while still using 16-bit `EncodeWorldPos`.

---

## Related constants (not toggles)

| Symbol | Value | Role |
|--------|-------|------|
| `GridData::waterPeriod_` | 200 | Binary `+0x2d4` / kiloblocks `liquidInterval_` |
| Lava long tick | `waterPeriod_ * 8` | Binary long deadline / kiloblocks lava |
| `TickWater(..., maxSteps)` | 8192 soft cap | Process full active set; not a throttle |
