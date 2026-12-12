# BMT=6 stairs face cull / inner step (2026-12-12)

## Bugs
1. `NeedFace` treated same stair neighbour `(st&7)==(nSt&7)` as full occluder on
   **every** face → inner riser and step tread vanished next to matching stairs.
2. Normal stair `+Y` was culled against full solid above; kiloblocks always keeps
   the mid-cell tread (`NeedFaceYP` returns 1).
3. Geometry used `(st+2)&3` while NeedFace used `st&3` with a different high-face
   map → high-side tests disagreed with the drawn boxes.
4. Per-face `AddBlockFace` only emitted the riser when that outer axis passed
   NeedFace; a solid neighbour on that axis dropped the interior step face.

## Fix
- Port kiloblocks-style BMT6 rules per binary face (YP/YN/high-side/sides).
- Emit stairs **once per cell** (`cls==6` with fence/door path).
- Always draw riser + mid tread plane; outer faces still gated by NeedFace.
