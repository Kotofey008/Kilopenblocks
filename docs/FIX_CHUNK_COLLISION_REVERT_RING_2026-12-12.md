# Collision regression after ring-bias + revert (2026-12-12)

## What went wrong
Ring `biasX_/biasZ_` made `CoordToIndex` write/read cells at physical
`(local+bias) mod size`, but **dozens of call sites** still decode indices as:

```text
lx = cellIndex % sizeX;  world = origin + lx
```

(`IndexToWorld`, collision AABBs, water tick, entity pending cell, lighting
queue decode, mesh paths). After the first `SetView`, solid blocks’ collision
boxes were placed at the **wrong world coordinates** (or empty slots) → no
collision outside the original load window (“spectator”).

Memmove was also replaced by per-cell `ClearColumnCells`, which is **slower**
than a bulk shift — lag did not improve.

## Fix
1. **Reverted** ring indexing: `CoordToIndex` / `LightMap::Index` are linear again.
2. **Restored** `SetView` overlap **memmove** (pure X / pure Z / diagonal temp).
3. **Kept** `columnModified_`: only save leaving columns that were edited since
   load/save (cuts disk work on boundary).
4. `biasX_/biasZ_` forced 0; left as stubs so headers compile.

True kiloblocks ring requires **inverse IndexToWorld everywhere** (or no
flat cellIndex at all). Not done here.

## Lag status
Boundary cost is again memmove of resident volume (+ light rebase) + optional
saves of dirty columns + 1–2 column loads/gens/frame. Dirty-only saves help;
eliminating hitch fully still needs modular columns end-to-end.
