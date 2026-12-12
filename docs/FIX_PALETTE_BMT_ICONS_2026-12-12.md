# Palette icons BMT 5/8/9 (2026-12-12)

## Cause
`UIGridModelMtl` draw in `UIElement.cpp` only special-cased torch, solid branch,
and stairs. Fence (5), lamp (8), gate (9) fell through to a **full face0 tile**
→ looked like ordinary cubes.

Binary / kiloblocks `GetBlockIcon`:
- **Fence:** centre post `0x38..0x48` full height
- **Lamp:** `GridLampBox(attach=2, W, H)` one face
- **Gate:** posts + centre bar + top/bottom rails (same closed mesh)

## Fix
2D silhouettes in palette cells mapped from 1/128 boxes (front view). Trapdoor
thin slab also added (BMT10) while there.
