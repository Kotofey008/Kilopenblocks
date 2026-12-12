# BMT=9 fence gate geometry (2026-12-12)

## Cause
Closed gate used a **single solid panel** between posts:

`emitAll(0x10, 0x10, 0x38, 0x70, 0x80, 0x48)`

That fills the whole middle → no openings, posts look weak next to a solid slab.

## Original (kiloblocks `AddGateFace`)
Closed gate is **three** middle pieces plus posts:
- Posts ±X or ±Z: `0x00–0x10` / `0x70–0x80` × thickness `0x38–0x48`
- Centre vertical bar: `0x30–0x50` × `0x20–0x70`
- Bottom rail: `0x10–0x70` × `0x10–0x20`
- Top rail: `0x10–0x70` × `0x70–0x80`

Holes sit left/right of the centre bar between the rails. Open state already matched wing+rail boxes.

## Fix
`Mesh.cpp` closed branch + `GetCellCollisionBoxArray` for cls 9 aligned to those boxes.
