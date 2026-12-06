# Liquid audit: 3rd-party (kiloblocks 2.0) + Ghidra 1.3.3 vs ExplorationLite_RE

Date: 2026-12-06

## Sources
- `3rd-party-proj/kiloblocks-main/src/game/GridDataWater.cpp` (~1647 lines)
- Ghidra `UpdateOneWaterState` @ 0x9d390 (`UpdateOneWaterState_ghidra.c`)
- Our prior ports: liquid_full / liquid_anim_flow / liquid_*_2026-12-05..06

## Confirmed shared model (already aligned)
- Liquid lives in **state**, world type stays 0
- Water: bit 0x2000; level `(st&0x1c00)>>10` 0..7
- Lava: bits 0x03c0, no 0x2000
- Any liquid mask 0x3fc0; dirty/update 0x4000
- Source states: water 0xE000, lava 0xC3C0
- SpreadWater/SpreadLava wake predicates (empty or higher-level same liquid; down special)
- FindFlow BFS for direction nibble when cannot fall
- GetWaterFlowDirection + kFlowUV still/flow mesh layers
- Tick schedule: period +0x2d4, deadline +0x2d8, lavaTick every 8 periods
- Height units for mesh: source 14/16, level n → 15-2n, full above → 1.0; terminal edge thins

## Discrepancies found in our prior structured rewrite
1. **Missing water↔lava solidification** (Ghidra + kiloblocks present, we lacked):
   - Water source (level 0) next to flowing lava (level 1, direction bit toward us, cannot fall) → **Cobblestone type 23**, clear liquid bits.
   - Lava source next to water (any mutual-flow neighbour or water above) → **Obsidian type 81**.
2. Feed collector treated any level-0 neighbour as source without requiring mutual IsFlowAllowed (already fixed earlier) and did not gate flowing feed on cannotFall the same way for all paths.
3. Lava level step used a simplified +1/+2; kiloblocks/Ghidra use `minAdj+1+(minAdj!=1?1:0)` and evaporate +2 when unsupported.
4. On dry-out we did not always wake the cell below (water column collapse).

## Fixes applied (this change)
- Full replacement of `GridData::UpdateOneWaterState` with structured port that includes:
  - Cobblestone / Obsidian conversion paths using binary type ids 23 / 81
  - Source rule ≥2 neighbour sources + support (solid or level-0 liquid below)
  - Fall-from-above forces level 1 then promotes to 0 when source rule holds
  - cannotFall-gated horizontal feed; level-7 water / level-6 lava do not spread
  - FindFlow nibble written into 0x03c0 for flowing cells that cannot fall
  - lavaTick_ gate for lava advance and empty-cell lava fill
  - Dry-out wakes horizontal neighbours and (water) the cell below
- SpreadWater / SpreadLava / FindFlow / GetWaterFlowDirection / scheduling left as previously binary-aligned (no texture / mesher / neighbour-module edits)

## Not ported (intentional / version delta)
- Kiloblocks 2.0 Material::flowFlags word and per-face sub-UV (2.0 layout 46 B)
- 2.0 higher-precision height field (0..128); we keep 1.3.3 0..16 units used by our mesher
- 2.0 StateBuffer / TrackedBits write path — we use SetState + linear 0x4000 scan (equivalent after desync fix)
- Lava burn table for solid types (jump table unrecovered cleanly in 1.3.3 Ghidra)

## Verification intent
- Place water source on dirt → lake forms, level ring 0..7
- Two sources adjacent + solid below → stay sources
- Water source next to flowing lava level-1 → cobble
- Lava source next to water → obsidian
- Waterfall (source over air) → thin terminal surface + flow UV
- Break source under pressure → column collapses, neighbours re-flow

## Pass 2 (2026-12-06 evening) — rendering + ice/obsidian

### GetWaterBlockHeight
Previously returned simplified 1..16 units without neighbour averaging.
Now full binary/kiloblocks algorithm:
- Average heights of self + connected same-liquid cells along (dx,dz) corner
- Mutual IsFlowAllowed gates for each step
- MinWaterHeight floor, flag bits
- Return `flag + h*8` in 0..0x80 (0x80 = full / covered above)
- Terminal edge (can fall into empty) clamps to thin surface

### Mesh
- `WaterHeightFrac` / `WaterCornerHeight`: divide by 128 (`*0.0078125f`)
- Corner samples via `GetWaterBlockHeight(x,y,z,±1,±1)` (binary GetWaterBlockFaceYP)
- Side/bottom faces use `MinWaterHeight*8/128` as bottom, not always y=0

### Activate ice / obsidian
- Ice = type **70**, Obsidian = type **81** (blocks.txt)
- ActivateCell already: 70 → water source 0xE000, 81 → lava source 0xC3C0
- canFall → pure source; else air then FindFlow|liquid
- IsActiveCellType includes 70, 81
- Solidification (liquid mix) still produces Cobble **23** / Obsidian **81**

### Unchanged (no neighbour-module edits beyond liquid mesh helpers)
- Spread / Tick / FindFlow / UpdateOneWaterState simulation
- TextureEffects, lighting, entity, UI
