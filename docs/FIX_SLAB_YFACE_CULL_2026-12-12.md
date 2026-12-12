# Partial BMT0 Y-face cull (2026-12-12)

## Bug
Stacking BMT=0 blocks with BH≠0/16 (any Index, e.g. BH=8) hid the contacting
top/bottom faces. Side faces were fine.

## Cause
`NeedFace` treated equal height + same upside bit (`state&4`) as “flush” for
**all** faces, including +Y/−Y. Two bottom-aligned half-slabs in Y and Y+1 do
**not** touch: tops sit at mid-cell with a gap — faces must stay.

## Binary / kiloblocks (`NeedFaceYP` / `NeedFaceYN`)
- **YP:** if `height≤15 && !(state&4)` → always emit (top mid-cell).
  Else hide only if neighbour is full **or** bottom-aligned (`!(ns&4)`).
- **YN:** if `height≤15 && (state&4)` → always emit.
  Else hide only if neighbour is full **or** upside (`ns&4`).

## Fix
`Mesh.cpp` `NeedFace` BMT0 branch: Y faces use the contact rules above; side
faces keep equal-height + same-upside cull.
