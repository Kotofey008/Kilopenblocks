# Chunk-boundary lag fix — ring bias (2026-12-12)

## Cause
`GridData::SetView` re-centered the resident window by **memmoving nearly the entire
cellTypes/cellStates volume** (and LightMap the same way) every time the player
crossed a 16-block column boundary. On mobile that is multi‑MB of copies on the
main thread → a short but very noticeable hitch.

kiloblocks avoids this with a **modular ring window** (`PosModInt`): physical
slots stay put; only the world→slot assignment changes.

## Fix (ring bias, no full Coord rewrite)
- `biasX_ / biasZ_` on `GridData`: physical index =
  `(windowLocal + bias) mod size` (same idea as PosMod).
- `SetView` now:
  1. Saves **only modified** leaving columns (column dirty flags).
  2. Clears leaving 16×Y×16 cells (no overlap memmove).
  3. Advances `bias` by the origin delta and updates `origin`.
  4. Queues incoming loads for `ProcessStreaming` (budget 2/frame, unchanged).
- `LightMap` mirrors the same bias; `RebaseToGrid` clears light for left columns
  instead of memmoving samples.
- `columnModified_` set on `SetCell` edits, cleared on save/load.

## Files
- `include/GridData.h`, `src/GridData.cpp`
- `include/Lighting.h`, `src/Lighting.cpp`

## Note
A full kiloblocks-style `ChunkColumn` table + PosMod everywhere remains a possible
later cleanup; this bias path removes the hitch while keeping world = origin+local
for all existing call sites.
