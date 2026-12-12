# Fix: display-Hz-dependent speed + chunk boundary hitch (2026-12-12)

## Symptom A — actions faster at 90/144 Hz, slower at 30 Hz
**Root cause:** `EntityPlayer::FixedUpdate` used a hard-coded `dt = 1/60` **once per render frame**.
The Android main loop is vsync-tied (`ALooper` + continuous `Frame`), so at 144 Hz physics ran ~2.4× per second, at 30 Hz ~0.5×.

**Binary (SimplePlayer::Update @ ~0xec9b0):** accumulates real frame time and runs **fixed substeps of 0.02 s**, then one residual step with the remainder.

**Reference (kiloblocks `main.cpp`):** measures `platform.GetTime()` delta, clamps, optionally forces 1/60 for scripted runs.

**Fix:**
- `GLApplication::Frame` measures monotonic `frameDt` (cap 0.1 s).
- `Game::Update(frameDt)` accumulates into `physicsAccum_` and calls `FixedUpdate(0.02)` in a loop (max 5 substeps), then residual.
- Water/SAU ticks, clouds, fluid anim, texture effects also use real `frameDt` / `frameMs`.
- Removed duplicate `game_.UpdateTime()` in Frame (Update already advances world clock) — that was double-speed day cycle.

## Symptom B — small lag when crossing chunk columns
**Root cause (ours vs kiloblocks):**
- **kiloblocks:** ring window (`PosModInt`) — columns stay put in memory; only leaving/entering columns are touched. No bulk shift.
- **Our RE:** linear `originX/Z` + `memmove` of almost the entire resident volume every 16 blocks (especially pure-X path: `sizeY * sizeZ` row memmoves), plus synchronous save of the leaving strip, then `ProcessStreaming(2)` gen/load.

**Mitigations applied / existing:**
- pure-X shift tightened (no lambda, same memmove — still O(volume) until ring rewrite).
- Leave-strip saves already batched in one storage transaction.
- Loads/gen budgeted at 2 columns/frame; mesh dirty drain 2–3 cols/frame.

**Longer-term (not in this change):** adopt kiloblocks-style modular ring addressing so SetView does not memmove the grid. That is the real fix for boundary hitch on large draw distances.

## Files touched
- `include/Entity.h`, `src/Entity.cpp` — `FixedUpdate(float dt)`
- `include/Game.h`, `src/Game.cpp` — `Update(float frameDt)`, `physicsAccum_`
- `src/GLApplication.cpp` — real frameDt, TickWater/TickSau ms, effects
- `src/GridData.cpp` — pureX shift cleanup
