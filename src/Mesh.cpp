#include "Mesh.h"
#include "Texture.h"
#include "TreeBuilder.h"
#include <algorithm>
#include <cstring>
#include <cmath>
#include <vector>
#include <cstdint>

void MeshBuffer::Create(int maxVerts, int maxIndices) {
    verts_.clear();
    indices_.clear();
    verts_.reserve(maxVerts > 0 ? maxVerts : 4096);
    indices_.reserve(maxIndices > 0 ? maxIndices : 6144);
}

void MeshBuffer::Clear() {
    verts_.clear();
    indices_.clear();
}

void MeshBuffer::ScaleVertexRgb(float s) {
    if (s > 0.999f && s < 1.001f) return;
    if (s < 0.f) s = 0.f;
    if (s > 4.f) s = 4.f;
    for (size_t i = 0; i < verts_.size(); ++i) {
        uint32_t c = verts_[i].color;
        int r = (int)(((c >> 16) & 255u) * s + 0.5f);
        int g = (int)(((c >> 8) & 255u) * s + 0.5f);
        int b = (int)((c & 255u) * s + 0.5f);
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        verts_[i].color = (c & 0xFF000000u) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }
}



void MeshBuffer::PushQuad(const PCT1Vertex verts[4]) {
    uint16_t base = (uint16_t)verts_.size();
    for (int i = 0; i < 4; ++i) verts_.push_back(verts[i]);
    indices_.push_back(base + 0);
    indices_.push_back(base + 1);
    indices_.push_back(base + 2);
    indices_.push_back(base + 0);
    indices_.push_back(base + 2);
    indices_.push_back(base + 3);
}

// ---------------------------------------------------------------------------
// NeedFace* recovery — template from NeedFaceXP @ 0x833d0 (1365 B)
//
// Verified control flow:
//   1. selfType = types[cellIndex]; material = table[selfType] (stride 34 at +0xe8)
//   2. neighbour in face direction (with dim wrap using +0x44)
//   3. neighType = types[neighbour]; neighMat = table[neighType]
//   4. jump table on material property byte (+0x01), values 0..0x0a
//   5. checks: material+0x02 opacity flag; state bits 0x03/0x07/0x0f
//   6. return 0 (cull), 1 (emit), 2 (special/partial)
//
// Material prop +0x01 classes observed: 0 solid, 3?, 5?, 6/7 special, 0x0a liquid-like
// LeavesQuality (+0xec) gates leaves path inside AddMesh, not inside NeedFace itself.
//
// Current implementation encodes recovered opaque/transparent rules without the
// full material table (not yet loaded as binary layout). Same rules applied to
// all six faces (NeedFaceXP/XN/YP/YN/ZP/ZN share structure; axis only changes
// neighbour offset).
// ---------------------------------------------------------------------------
// NeedFace* recovery from rizin jumptables (NeedFaceXP @ 0x833d0 family).
//
// PIC tables resolved (NeedFaceXP non-boundary / boundary):
//   BMT 0 → complex height/state path (0x835c0 / 0x83678)
//   BMT 1,2,3,4 → return 0 (0x83460)  // not used in solid path
//   BMT 5 → return 1 (0x834d8)
//   BMT 6 → complex stairs (0x834e0 / 0x83658)
//   BMT 7 → complex door (0x83550 / 0x83630)
//   BMT 8 → state&7==3 ? 2 : 1 (0x834b0)
//   BMT 9,10 → return 3 (0x834d0)
//
// Return values used by AddBlockFace:
//   0 = cull face
//   1 = emit full face
//   2 = partial / special (slab height, stairs step, …)
//   3 = special (trapdoor/gate style)
//
// Project face numbering: 0=+X 1=-X 2=+Y 3=-Y 4=+Z 5=-Z
// Binary AddBlockFace face arg: 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN
// (caller maps; this function stays on project convention.)
// ---------------------------------------------------------------------------
int RegionMesher::NeedFace(GridData& grid, int x, int y, int z, int face) {
    // Full BMT 0..10 NeedFace logic adapted from Kiloblocks 2.0 control flow
    // and 1.3.3 jump-table outlines. Face order: our 0=+X 1=-X 2=+Y 3=-Y 4=+Z 5=-Z.
    // Return: 0=none, 1=emit, 2=partial/outer, 3=always (gate/trapdoor).
    int selfIdx = grid.CoordToIndex(x, y, z);
    if (selfIdx < 0) return 0;
    unsigned char selfType = grid.cellTypes[selfIdx];
    if (selfType == 0) return 0;

    const Material* selfMat = grid.GetMaterial((int)selfType);
    if (!selfMat) return 1;

    const uint8_t selfBmt = selfMat->prop01();
    if (selfBmt > 10) return 0;

    int nx = x, ny = y, nz = z;
    switch (face) {
        case 0: nx++; break;
        case 1: nx--; break;
        case 2: ny++; break;
        case 3: ny--; break;
        case 4: nz++; break;
        case 5: nz--; break;
        default: return 0;
    }
    int nIdx = grid.CoordToIndex(nx, ny, nz);
    unsigned short selfSt = (selfIdx < (int)grid.cellStates.size()) ? grid.cellStates[selfIdx] : 0;
    const uint8_t selfHt = selfMat->height();
    const bool selfAll = selfMat->allFaces();
    const bool selfUpside = (selfSt & 4) != 0;

    // --- Classes that never use solid-path NeedFace (dedicated emitters) ---
    if (selfBmt == 1 || selfBmt == 2 || selfBmt == 3 || selfBmt == 4)
        return 0;

    // Fence: always emit (post + bars drawn from every face pass)
    if (selfBmt == 5)
        return 1;

    // Lamp: binary NeedFaceXP @ 0x834b0 — (state&7)==3 → 2 else 1
    if (selfBmt == 8)
        return ((selfSt & 7) == 3) ? 2 : 1;

    // Gate / trapdoor (roof window): table → 3
    if (selfBmt == 9 || selfBmt == 10)
        return 3;

    // Door (BMT 7): panel face + open-bit aware
    // kDoorFace[st&0xf] is binary face of the panel (0=XP..5=ZN).
    if (selfBmt == 7) {
        static const int kDoorFace[16] = {
            2, 3, 5, 0, 2, 3, 5, 0, 3, 5, 0, 2, 0, 2, 3, 5
        };
        int panelBin = kDoorFace[selfSt & 0xf];
        int panelOur = BinToOurFace(panelBin);
        // Missing neighbour: always show
        if (nIdx < 0) {
            return (face == panelOur) ? 2 : 1;
        }
        unsigned char nType = grid.cellTypes[nIdx];
        const Material* nMat = grid.GetMaterial((int)nType);
        unsigned short nSt = (nIdx < (int)grid.cellStates.size()) ? grid.cellStates[nIdx] : 0;
        uint8_t nBmt = nMat ? nMat->prop01() : 0;
        if (nType == 0)
            return (face == panelOur) ? 2 : 1;
        if (nBmt == 7) {
            // Cull only if neighbour door panel covers same face
            int nPanel = BinToOurFace(kDoorFace[nSt & 0xf]);
            return (nPanel == face) ? 0 : 2;
        }
        if (nBmt != 0)
            return 2;
        // Solid neighbour: hide if full height covers
        uint8_t nHt = nMat ? nMat->height() : 0x10;
        if (nHt > 0x0f) return 0;
        return 2;
    }

    // Stairs (BMT 6) — kiloblocks GridDataFaces NeedFace* case 6.
    // Raw dir = state&3 (same bits as neighbour tests). Do NOT use the
    // geometry (st+2)&3 here; that mapping is only for AddBlockFace boxes.
    //
    // Critical fixes vs prior host:
    //  - Never blanket-cull all faces when neighbour is same stair (inner riser
    //    and step tread share face axes with outer walls).
    //  - Normal (!upper) +Y always stays visible (tread mid-cell) even under a
    //    full solid above — same as kiloblocks NeedFaceYP.
    //  - Upper -Y always stays visible for the same reason.
    if (selfBmt == 6) {
        const int dir = selfSt & 3;
        const bool upper = selfUpside;
        // Binary face for this ourFace (0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN)
        static const int kOurToBin[6] = { 0, 3, 1, 4, 2, 5 };
        const int bf = (face >= 0 && face < 6) ? kOurToBin[face] : 0;

        auto hiddenVs = [&](unsigned char nType, const Material* nMat) -> int {
            if (nType == 0 || !nMat) return 2;
            if (nType == selfType) return 0;
            if (nMat->prop02() == 0) return 0; // opaque
            return 2;
        };

        if (nIdx < 0) {
            // Boundary: high-side face is partial (return 3-ish → 2); others full-ish
            if (bf == 1) return upper ? 2 : 1; // YP
            if (bf == 4) return upper ? 1 : 2; // YN
            // XP high when dir==3, XN when dir==1, ZP when dir==0, ZN when dir==2
            if ((bf == 0 && dir == 3) || (bf == 3 && dir == 1) ||
                (bf == 2 && dir == 0) || (bf == 5 && dir == 2))
                return 2;
            return 2;
        }

        unsigned char nType = grid.cellTypes[nIdx];
        const Material* nMat = grid.GetMaterial((int)nType);
        unsigned short nSt = (nIdx < (int)grid.cellStates.size()) ? grid.cellStates[nIdx] : 0;
        uint8_t nBmt = nMat ? nMat->prop01() : 0;
        uint8_t nHt = nMat ? nMat->height() : 0x10;
        const int ndir = nSt & 3;
        const bool nUpper = (nSt & 4) != 0;

        if (nType == 0)
            return 2;

        // --- YP (bf==1) ---
        if (bf == 1) {
            if (upper) {
                // Top of upper stair reaches cell top — can hide against cover
                if (nBmt != 6 && nBmt != 0)
                    return (nHt < 16) ? 2 : 0;
                if (nHt > 15) return 0;
                return nUpper ? 2 : 0; // upside neigh → gap; bottom neigh → hide
            }
            // Normal stair: tread is mid-cell → ALWAYS emit (kiloblocks return 1/3)
            if (nBmt == 6) {
                if (nUpper && ((selfSt ^ nSt) & 3) == 0) return 1;
                return 2;
            }
            if (nBmt != 0)
                return 2;
            if (nHt > 15) return 1;
            return nUpper ? 2 : 1;
        }

        // --- YN (bf==4) ---
        if (bf == 4) {
            if (upper) {
                // Upper stair bottom is mid-cell → ALWAYS emit
                if (nBmt == 6) {
                    if (!nUpper && ((selfSt ^ nSt) & 3) == 0) return 1;
                    return 2;
                }
                if (nBmt != 0) return 2;
                if (nHt > 15) return 1;
                return !nUpper ? 2 : 1;
            }
            // Normal: bottom on cell floor — hide against full / upside below
            if (nBmt != 6 && nBmt != 0)
                return (nHt < 16) ? 2 : 0;
            if (nHt > 15) return 0;
            return !nUpper ? 2 : 0;
        }

        // --- Horizontal faces XP/XN/ZP/ZN ---
        // "High-side" binary face for dir: 3→XP(0), 1→XN(3), 0→ZP(2), 2→ZN(5)
        const bool isHighSide =
            (bf == 0 && dir == 3) || (bf == 3 && dir == 1) ||
            (bf == 2 && dir == 0) || (bf == 5 && dir == 2);

        if (isHighSide) {
            // Facing out of the tall half — partial cover rules (kb dir==face)
            if (nType == selfType && selfMat->allFaces()) return 3;
            if (nBmt != 0) {
                if (nBmt == 6) {
                    if (ndir == dir) return 1; // same high-side facing
                    return ((selfSt ^ nSt) & 4) == 0 ? 1 : 3;
                }
                return 2;
            }
            if (nHt > 15) return 1; // still show high silhouette against full
            if (nHt <= 7) return 2;
            return ((nSt ^ selfSt) & 4) == 0 ? 1 : 3;
        }

        // Non-high side: may be fully covered by matching neighbour solid/stair
        if (nBmt == 6) {
            // kiloblocks-style dir pairs — never hide solely because (st&7) matches
            if (((nSt ^ selfSt) & 4) != 0) {
                // different upper bit: hide only if neighbour high-side faces us
                if (bf == 0) return ndir != 3 ? 2 : 0;
                if (bf == 3) return ndir != 1 ? 2 : 0;
                if (bf == 2) return ndir != 0 ? 2 : 0;
                if (bf == 5) return ndir != 2 ? 2 : 0;
                return 2;
            }
            // same upper: hide when neighbour orientation covers this side
            if (bf == 0) { // XP
                if (dir == 1) return ndir != 3 ? 2 : 0;
                if (dir == 0) return (ndir == 0 || ndir == 3) ? 0 : 2;
                return (unsigned)(ndir - 2) < 2u ? 0 : 2;
            }
            if (bf == 3) { // XN
                if (dir == 3) return ndir != 1 ? 2 : 0;
                if (dir == 0) return ndir < 2 ? 0 : 2;
                if (dir == 2) return (unsigned)(ndir - 1) < 2u ? 0 : 2;
                return 0;
            }
            if (bf == 2) { // ZP
                if (dir == 3) return (ndir == 3 || ndir == 0) ? 0 : 2;
                if (dir == 1) return ndir < 2 ? 0 : 2;
                return ndir != 0 ? 2 : 0;
            }
            if (bf == 5) { // ZN
                if (dir == 3) return (unsigned)(ndir - 2) < 2u ? 0 : 2;
                if (dir == 1) return (unsigned)(ndir - 1) < 2u ? 0 : 2;
                if (dir == 0) return ndir != 2 ? 2 : 0;
                return 0;
            }
            return 2;
        }
        if (nBmt != 0)
            return 2;
        // BMT0 neighbour
        if (nHt < 16) return 2;
        return 0; // full solid covers non-high side
    }

    // ========== BMT 0 solid / slab ==========
    if (selfBmt != 0)
        return 1; // safety for any stray class

    const int leavesQ = (int)grid.GetLeavesQuality();
    // kiloblocks SameTypeBack / Hidden: All=1 non-leaf always keeps faces;
    // leaf types (10/20/85) only keep same-type faces on Fancy (2).
    // Fast (1) treats leaf All=1 like ordinary MBI=1 (cull same-type / EqualGroup).
    auto isLeafType = [](unsigned char t) {
        return t == 10 || t == 20 || t == 0x14 || t == 0x55 || t == 85 ||
               t == 119 || t == 120 || t == 121;
    };
    // Hidden(g, type, ntype, n): opaque (pass/MBI==0) occludes; transparent only
    // occludes if EqualGroup (Off leaves among leaf types). Same type → occlude
    // unless SameTypeBack already forced a visible result.
    auto neighbourOccludes = [&](unsigned char nType, const Material* nMat) -> bool {
        if (nType == 0 || !nMat) return false;
        if (nType == selfType) return true;
        // pass == MBI (prop02): 0 = opaque solid
        if (nMat->prop02() == 0) return true;
        // EqualGroup only when LeavesQuality==Off
        if (leavesQ == (int)GridData::LeavesQuality::Off &&
            isLeafType(selfType) && isLeafType(nType))
            return true;
        return false; // MBI1/2 glass etc. do not hide adjacent solid faces
    };

    if (nIdx < 0) {
        if (face == 2) {
            if (selfHt > 0x0f) return 2;
            return selfUpside ? 2 : 1;
        }
        if (face == 3) {
            if (selfHt > 0x0f) return 2;
            return selfUpside ? 1 : 2;
        }
        return (selfHt < 0x10) ? 2 : 1;
    }

    unsigned char nType = grid.cellTypes[nIdx];
    const Material* nMat = grid.GetMaterial((int)nType);
    unsigned short nSt = (nIdx < (int)grid.cellStates.size()) ? grid.cellStates[nIdx] : 0;
    uint8_t nBmt = nMat ? nMat->prop01() : 0;
    uint8_t nHt = nMat ? nMat->height() : 0x10;

    // Same-type All faces (kiloblocks SameTypeBack)
    if (nType == selfType && selfType != 0 && selfAll) {
        if (!isLeafType(selfType))
            return 2; // glass etc. — always keep faces
        // Leaves: Fancy → keep; Fast/Off → fall through to Hidden (cull)
        if (leavesQ == (int)GridData::LeavesQuality::Fancy)
            return 2;
        return 0;
    }

    if (nType == 0)
        return (selfHt < 0x10) ? 2 : 1;

    // Neighbour non-solid mesh class → always show
    if (nBmt != 0) {
        if (nBmt == 6) {
            int nDir = nSt & 3;
            static const int kHighFace[4] = { 4, 5, 0, 1 };
            int nHigh = kHighFace[nDir];
            if (face != nHigh && nHt > 8 && selfHt <= 8)
                return neighbourOccludes(nType, nMat) ? 0 : 2;
            return 2;
        }
        return 2;
    }

    // Both BMT 0 — kiloblocks NeedFaceYP/YN/XP (GridDataFaces.cpp).
    //
    // Y faces are special: a partial slab only touches the cell boundary on the
    // side it is aligned to. Equal BH + same bit4 must NOT cull YP/YN — stacked
    // bottom-slabs leave a gap; only geometry that actually meets the shared
    // plane may hide the face.
    //
    // NeedFaceYP (face==2):
    //   if selfHt<=15 && !selfUpside → always emit (top is mid-cell)
    //   else if n full OR n bottom-aligned → Hidden; if n upside → emit
    // NeedFaceYN (face==3):
    //   if selfHt<=15 && selfUpside → always emit (bottom is mid-cell)
    //   else if n full OR n upside → Hidden; if n bottom-aligned → emit
    //
    // Side faces (0/1/4/5): equal height + same upside bit → Hidden (flush).
    const bool nUpside = (nSt & 4) != 0;
    const bool nFull = (nHt > 0x0f);
    const bool selfFull = (selfHt > 0x0f);

    if (face == 2) { // +Y
        if (!selfFull && !selfUpside)
            return 2; // or 1; mid-cell top always visible
        // Self reaches top of cell (full or upside partial)
        if (nFull || !nUpside)
            return neighbourOccludes(nType, nMat) ? 0 : 2;
        return 2; // neighbour upside → starts mid-cell above → gap
    }
    if (face == 3) { // -Y
        if (!selfFull && selfUpside)
            return 2; // mid-cell bottom always visible
        // Self reaches bottom of cell (full or bottom partial)
        if (nFull || nUpside)
            return neighbourOccludes(nType, nMat) ? 0 : 2;
        return 2; // neighbour bottom partial → does not reach its top → gap
    }

    // Side faces — height/upside flush test
    if (nFull) {
        if (selfFull)
            return neighbourOccludes(nType, nMat) ? 0 : 2;
        // Partial against full side: still visible (side is shorter) unless same
        // upside bit and we treat full as covering — binary uses Hidden only when
        // neighbour fully covers; partial side always shows against full.
        return 2;
    }
    if (nHt < selfHt)
        return 2;
    if (nHt == selfHt) {
        if (((selfSt ^ nSt) & 4) == 0)
            return neighbourOccludes(nType, nMat) ? 0 : 2;
        return 2;
    }
    return 2; // n taller partial → still show our side
}

bool RegionMesher::IsSolid(GridData& grid, int x, int y, int z) {
    int idx = grid.CoordToIndex(x, y, z);
    if (idx < 0) return false;
    unsigned char t = grid.cellTypes[idx];
    if (t == 0) return false;
    const Material* mat = grid.GetMaterial((int)t);
    if (mat) {
        // Collision solid: Col set and not a pure decoration class
        uint8_t cls = mat->prop01();
        if (cls == 1 || cls == 2 || cls == 3) return false; // flower/torch/ladder
        if (!mat->col()) return false;
        return true;
    }
    if (t == 11) return false;
    if (t == 10 || t == 20 || t == 17 || t == 18) return false;
    if (t == 12 || t == 13 || t == 14) return false;
    return true;
}

bool RegionMesher::IsWaterCell(GridData& grid, int x, int y, int z) {
    // Ghidra: liquid water iff (state & 0x2000). Type is normally 0.
    int idx = grid.CoordToIndex(x, y, z);
    if (idx < 0 || idx >= (int)grid.cellStates.size()) return false;
    return (grid.cellStates[idx] & 0x2000) != 0;
}

bool RegionMesher::IsLavaCell(GridData& grid, int x, int y, int z) {
    // Ghidra Region::AddMesh: (state & 0x3c0) != 0 && (state & 0x2000) == 0
    int idx = grid.CoordToIndex(x, y, z);
    if (idx < 0 || idx >= (int)grid.cellStates.size()) return false;
    unsigned short st = grid.cellStates[idx];
    return (st & 0x03c0) != 0 && (st & 0x2000) == 0;
}

int RegionMesher::CellLiquidType(GridData& grid, int x, int y, int z) {
    if (IsWaterCell(grid, x, y, z)) return 0; // LiquidWater
    if (IsLavaCell(grid, x, y, z)) return 1;  // LiquidLava
    return -1;
}

// GetWaterBlockHeight @ 0x8b4a0
// Units 0..16 (MaxWaterHeight returns 0x10). Binary:
//   water above + flow → 0x80 (full block in <<7 mesh space = 16/16)
//   level==0 (source): height = 0x0e (14)
//   level>0: height = 0x0f - 2*level  (13,11,…,1)
// Strip low flag bits (0 or 2) from GetWaterBlockHeight; keep h*8 and 0x80 cover.
static float WaterUnitsToFrac(int units) {
    if (units <= 0) return 0.f;
    if (units >= 0x80) return 1.f;
    int h8 = units & ~7; // drop flag 0/2
    if (h8 <= 0) return 0.f;
    if (h8 >= 0x80) return 1.f;
    return (float)h8 * 0.0078125f; // /128
}

float RegionMesher::WaterHeightFrac(GridData& grid, int x, int y, int z) {
    return WaterUnitsToFrac(grid.GetWaterBlockHeight(x, y, z, 0, 0));
}

// Corner height — kiloblocks GetWaterBlockFaceYP.
// Also take max with the neighbour cell's sample of the same corner so horizontal
// channels share an identical edge height (no visual seams).
static float WaterCornerHeight(GridData& grid, int x, int y, int z, int cx, int cz) {
    int dx = (cx == 0) ? -1 : 1;
    int dz = (cz == 0) ? -1 : 1;
    int units = grid.GetWaterBlockHeight(x, y, z, dx, dz);

    auto pure = [](int u) -> int {
        if (u <= 0) return 0;
        if (u >= 0x80) return 0x80;
        return u & ~7;
    };
    auto sameLiqAt = [&](int ix, int iz) -> bool {
        int i0 = grid.CoordToIndex(x, y, z);
        int i1 = grid.CoordToIndex(ix, y, iz);
        if (i0 < 0 || i1 < 0) return false;
        if (i0 >= (int)grid.cellStates.size() || i1 >= (int)grid.cellStates.size()) return false;
        unsigned short s0 = grid.cellStates[i0], s1 = grid.cellStates[i1];
        bool w0 = (s0 & 0x2000) != 0, w1 = (s1 & 0x2000) != 0;
        if (w0 && w1) return true;
        bool l0 = (s0 & 0x3c0) != 0 && !w0;
        bool l1 = (s1 & 0x3c0) != 0 && !w1;
        return l0 && l1;
    };

    int best = pure(units);
    int sx = x + (dx > 0 ? 1 : -1);
    int sz = z + (dz > 0 ? 1 : -1);
    if (sameLiqAt(sx, z)) {
        int u = pure(grid.GetWaterBlockHeight(sx, y, z, -dx, dz));
        if (u > best) best = u;
    }
    if (sameLiqAt(x, sz)) {
        int u = pure(grid.GetWaterBlockHeight(x, y, sz, dx, -dz));
        if (u > best) best = u;
    }
    if (sameLiqAt(sx, sz)) {
        int u = pure(grid.GetWaterBlockHeight(sx, y, sz, -dx, -dz));
        if (u > best) best = u;
    }
    return WaterUnitsToFrac(best);
}

// WaterNeedFace* — aligned to kiloblocks GridDataWater.cpp.
// Critical: never emit internal faces between stacked/adjacent same-liquid cells
// when mutual flow is allowed; that was causing interior “block grid” + wild lighting.
int RegionMesher::WaterNeedFace(GridData& grid, int x, int y, int z, int face) {
    int lt = CellLiquidType(grid, x, y, z);
    if (lt < 0) return 0;
    int nx = x, ny = y, nz = z;
    GridData::FlowType outF = GridData::FlowXP, inF = GridData::FlowXN;
    switch (face) {
        case 0: nx++; outF = GridData::FlowXP; inF = GridData::FlowXN; break;
        case 1: nx--; outF = GridData::FlowXN; inF = GridData::FlowXP; break;
        case 2: ny++; outF = GridData::FlowYP; inF = GridData::FlowYN; break;
        case 3: ny--; outF = GridData::FlowYN; inF = GridData::FlowYP; break;
        case 4: nz++; outF = GridData::FlowZP; inF = GridData::FlowZN; break;
        case 5: nz--; outF = GridData::FlowZN; inF = GridData::FlowZP; break;
        default: return 0;
    }
    int self = grid.CoordToIndex(x, y, z);
    int ni = grid.CoordToIndex(nx, ny, nz);
    if (self < 0) return 0;
    if (ni < 0) return 1;

    auto sameLiquidMutual = [&](int a, int b, GridData::FlowType fa, GridData::FlowType fb) -> bool {
        int nlt = CellLiquidType(grid,
            (b == ni) ? nx : x, (b == ni) ? ny : y, (b == ni) ? nz : z);
        if (nlt != lt) return false;
        return (grid.IsFlowAllowed(a, fa) & grid.IsFlowAllowed(b, fb)) != 0;
    };

    // --- YP / YN (WaterNeedFaceYP / YN) ---
    if (face == 2) { // +Y
        if (sameLiquidMutual(self, ni, outF, inF))
            return 0; // liquid column continues upward → no surface
        // Against solid above: emit unless opaque full-height covers the surface.
        if (ni < (int)grid.cellTypes.size()) {
            unsigned char nt = grid.cellTypes[ni];
            if (nt != 0) {
                const Material* nm = grid.GetMaterial((int)nt);
                if (nm && nm->prop02() == 0 && nm->height() >= 0x10)
                    return 0;
            }
        }
        return 1;
    }
    if (face == 3) { // -Y
        if (sameLiquidMutual(self, ni, outF, inF))
            return 0; // liquid below → no bottom between stacked cells
        if (ni < (int)grid.cellTypes.size()) {
            unsigned char nt = grid.cellTypes[ni];
            if (nt != 0) {
                const Material* nm = grid.GetMaterial((int)nt);
                if (nm && nm->prop02() == 0 && nm->height() >= 0x10)
                    return 0;
            }
        }
        return 1;
    }

    // --- Side faces (XP/XN/ZP/ZN) ---
    // Binary: if neighbour same liquid + mutual flow:
    //   if self has liquid above → cull
    //   if neighbour lacks liquid above → special (WaterNeedFaceYP of neighbour);
    //     we approximate as: only emit if heights differ enough (corner path),
    //     otherwise cull internal bulk faces.
    //   if both have liquid above → cull
    int nlt = CellLiquidType(grid, nx, ny, nz);
    if (nlt == lt &&
        (grid.IsFlowAllowed(self, outF) & grid.IsFlowAllowed(ni, inF)) != 0) {
        // IsWaterYP(self): same liquid one cell up with mutual Y flow
        auto hasLiquidAbove = [&](int cx, int cy, int cz, int cidx) -> bool {
            int up = grid.CoordToIndex(cx, cy + 1, cz);
            if (up < 0) return false;
            if (CellLiquidType(grid, cx, cy + 1, cz) != lt) return false;
            return (grid.IsFlowAllowed(cidx, GridData::FlowYP) &
                    grid.IsFlowAllowed(up, GridData::FlowYN)) != 0;
        };
        if (hasLiquidAbove(x, y, z, self))
            return 0;
        if (hasLiquidAbove(nx, ny, nz, ni))
            return 0;
        // Surface-level adjacent liquids of equal height: no internal wall;
        // height seams are expressed on the top face (corner heights), not sides.
        float hs = WaterHeightFrac(grid, x, y, z);
        float hn = WaterHeightFrac(grid, nx, ny, nz);
        if (std::fabs(hs - hn) < 0.02f)
            return 0;
        // Different surface heights → thin vertical seam is intentional.
        return 1;
    }

    // vs solid / air / other fluid
    if (ni < (int)grid.cellTypes.size()) {
        unsigned char nt = grid.cellTypes[ni];
        if (nt == 0)
            return 1; // air (or other-liquid already handled above if nlt mismatch)
        if (nlt >= 0 && nlt != lt)
            return 1; // water|lava interface
        const Material* nm = grid.GetMaterial((int)nt);
        if (!nm)
            return 1;
        if (nm->prop02() != 0)
            return 1; // glass / leaves — keep liquid face
        if (nm->height() >= 0x10)
            return 0; // full opaque — avoid z-fight
        return 1;     // partial solid
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Face index maps: our 0=+X 1=-X 2=+Y 3=-Y 4=+Z 5=-Z
// binary AddBlockFace: 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN
// Material UV slots follow binary order XP YP ZP XN YN ZN.
// ---------------------------------------------------------------------------
int RegionMesher::OurToBinFace(int ourFace) {
    static const int m[6] = { 0, 3, 1, 4, 2, 5 };
    return (ourFace >= 0 && ourFace < 6) ? m[ourFace] : 0;
}
int RegionMesher::BinToOurFace(int binFace) {
    static const int m[6] = { 0, 2, 4, 1, 3, 5 };
    return (binFace >= 0 && binFace < 6) ? m[binFace] : 0;
}

// UVR face remap table from libExplorationLite.so @ 0x10a1a0 (24 dwords).
// Index = binaryFace + facing*6; values are material face indices in binary
// order: 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN. Used when (UVR & 1) != 0.
// AddBlockFace @ ghidra: iVar18 = table[param_5 + (state&3)*6].
static const int kUvrFaceTable[4][6] = {
    { 0, 1, 2, 3, 4, 5 }, // facing 0
    { 5, 1, 0, 2, 4, 3 }, // facing 1
    { 3, 1, 5, 0, 4, 2 }, // facing 2
    { 2, 1, 3, 5, 4, 0 }, // facing 3
};

// ConfigureState stores state&3 = argmin{lx,lz,-lx,-lz}. World face toward the
// player is opposite look; table facing 0 keeps mat ZP on world ZP, so player
// looking +Z would see ZN. Index the table with (state+2)&3 so front faces the
// player (validated for UVR=1).
// UVR bit flags (material[+0x08], kiloblocks m.uvRot / binary param_4[8]):
//   bit0 (1): remap material face UVs via kRotFace[state&3][worldFace]
//   bit1 (2): rotate UV corners on Y faces (binary face 1/4 = our +Y/-Y)
//   bit2 (4): remap state facing 1→3, 2→0 before table index
// UVR=3 = bit0|bit1. No (facing+2) — that broke EXPS world encoding.
static int UvrTableFacing(int stateFacing, uint8_t uvr) {
    int f = stateFacing & 3;
    if (uvr & 4) {
        if (f == 1) f = 3;
        else if (f == 2) f = 0;
    }
    return f;
}

void RegionMesher::FaceUV(const Material& mat, int ourFace, float& u0, float& v0, float& u1, float& v1,
                          unsigned short orientState) {
    uint8_t uvr = mat.uvr();
    int binFace = OurToBinFace(ourFace); // 0=XP .. 5=ZN
    int matBin = binFace;
    if (uvr != 0) {
        if (uvr & 1) {
            int facing = UvrTableFacing((int)(orientState & 3), uvr);
            matBin = kUvrFaceTable[facing][binFace];
        }
        // UVR bit1 only affects Y-face corner rotation in EmitAxisFace (not tile pick)
    }
    Texture::TileUV((int)mat.uFace(matBin), (int)mat.vFace(matBin), u0, v0, u1, v1);
}

uint32_t RegionMesher::FaceColor(const LightMap* lights, int x, int y, int z, int face) {
    if (!lights) return 0xFFFFFFFFu;
    // Do NOT lift dark colors — that hid all cave/ice/water attenuation
    // (sky0+block0 became 0xC0C0C0 ≈ "level 9" everywhere underground).
    return lights->GetLightColor(lights->GetFaceLight(x, y, z, face));
}

void RegionMesher::EmitFace(MeshBuffer& out, int x, int y, int z, int face,
                            float u0, float v0, float u1, float v1, uint32_t color,
                            int uvRot) {
    EmitAxisFace(out, (float)x, (float)y, (float)z,
                 (float)x + 1.f, (float)y + 1.f, (float)z + 1.f,
                 face, u0, v0, u1, v1, color, uvRot);
}

// Emit one face of an AABB [x0,x1]×[y0,y1]×[z0,z1] (world cell units).
void RegionMesher::EmitAxisFace(MeshBuffer& out, float x0, float y0, float z0,
                                float x1, float y1, float z1, int ourFace,
                                float u0, float v0, float u1, float v1, uint32_t color,
                                int uvRot) {
    PCT1Vertex v[4];
    auto set = [&](int i, float px, float py, float pz, float u, float vv) {
        v[i].x = px; v[i].y = py; v[i].z = pz;
        v[i].color = color; v[i].u = u; v[i].v = vv;
    };
    // Default UV corners in Emit order.
    float cu[4] = { u0, u0, u1, u1 };
    float cv[4] = { v1, v0, v0, v1 };
    // UVR&2 Y-face path: uvRot bit2 set marks binary local_28 layouts; low 2 bits = facing.
    if ((uvRot & 4) != 0 && (ourFace == 2 || ourFace == 3)) {
        static const int kYuv[4][8] = {
            { 0, 0,  0,16,  16,16,  16, 0 },
            { 0,16, 16,16,  16, 0,   0, 0 },
            {16,16, 16, 0,   0, 0,   0,16 },
            {16, 0,  0, 0,   0,16,  16,16 },
        };
        int f = uvRot & 3;
        for (int i = 0; i < 4; ++i) {
            int bu = kYuv[f][i * 2];
            int bv = kYuv[f][i * 2 + 1];
            cu[i] = (bu == 0) ? u0 : u1;
            cv[i] = (bv == 0) ? v0 : v1;
        }
    }
    switch (ourFace) {
        case 0: // +X at x1
            set(0, x1, y0, z0, cu[0], cv[0]); set(1, x1, y1, z0, cu[1], cv[1]);
            set(2, x1, y1, z1, cu[2], cv[2]); set(3, x1, y0, z1, cu[3], cv[3]); break;
        case 1: // -X at x0
            set(0, x0, y0, z1, cu[0], cv[0]); set(1, x0, y1, z1, cu[1], cv[1]);
            set(2, x0, y1, z0, cu[2], cv[2]); set(3, x0, y0, z0, cu[3], cv[3]); break;
        case 2: // +Y at y1
            set(0, x0, y1, z0, cu[0], cv[0]); set(1, x0, y1, z1, cu[1], cv[1]);
            set(2, x1, y1, z1, cu[2], cv[2]); set(3, x1, y1, z0, cu[3], cv[3]); break;
        case 3: // -Y at y0
            set(0, x0, y0, z1, cu[0], cv[0]); set(1, x0, y0, z0, cu[1], cv[1]);
            set(2, x1, y0, z0, cu[2], cv[2]); set(3, x1, y0, z1, cu[3], cv[3]); break;
        case 4: // +Z at z1
            set(0, x1, y0, z1, cu[0], cv[0]); set(1, x1, y1, z1, cu[1], cv[1]);
            set(2, x0, y1, z1, cu[2], cv[2]); set(3, x0, y0, z1, cu[3], cv[3]); break;
        case 5: // -Z at z0
            set(0, x0, y0, z0, cu[0], cv[0]); set(1, x0, y1, z0, cu[1], cv[1]);
            set(2, x1, y1, z0, cu[2], cv[2]); set(3, x1, y0, z0, cu[3], cv[3]); break;
        default: return;
    }
    out.PushQuad(v);
}


// ---------------------------------------------------------------------------
// Geometry / UV helpers — crop within atlas tile (1/16 units), never scale.
// Binary/kiloblocks: BoxUV maps box edges in 1/8 mesh units → 0..16 tile space.
// ---------------------------------------------------------------------------
namespace {

// Atlas tile → full UV, then crop by [cu0,cu1]x[cv0,cv1] in 0..16 tile pixels.
inline void TileCropUV(int tileU, int tileV,
                       float cu0, float cv0, float cu1, float cv1,
                       float& u0, float& v0, float& u1, float& v1) {
    float bu0, bv0, bu1, bv1;
    Texture::TileUV(tileU, tileV, bu0, bv0, bu1, bv1);
    const float du = (bu1 - bu0) / 16.f;
    const float dv = (bv1 - bv0) / 16.f;
    u0 = bu0 + cu0 * du;
    v0 = bv0 + cv0 * dv;
    u1 = bu0 + cu1 * du;
    v1 = bv0 + cv1 * dv;
}

// Material face tile in binary order 0=XP..5=ZN
inline void MatTile(const Material& m, int binFace, int& tu, int& tv) {
    tu = (int)m.uFace(binFace);
    tv = (int)m.vFace(binFace);
}

// Box in 1/128 mesh units relative to cell: b[0..5] = x0,y0,z0,x1,y1,z1
// Cropped UV for one binary face of that box (kiloblocks BoxUV).
inline void BoxCropUV(const Material& m, int binFace, const int* b,
                      float& u0, float& v0, float& u1, float& v1,
                      float uv[8]) {
    int tu, tv;
    MatTile(m, binFace, tu, tv);
    auto d8 = [](int v) { return v / 8; };
    int x0 = d8(b[0]), y0 = d8(b[1]), z0 = d8(b[2]);
    int x1 = d8(b[3]), y1 = d8(b[4]), z1 = d8(b[5]);
    int t[8];
    switch (binFace) {
        case 0: { int a[8] = {16-z0,16-y1, 16-z1,16-y1, 16-z1,16-y0, 16-z0,16-y0}; memcpy(t,a,sizeof t); break; }
        case 1: { int a[8] = {16-z0,x0, 16-z1,x0, 16-z1,x1, 16-z0,x1}; memcpy(t,a,sizeof t); break; }
        case 2: { int a[8] = {x1,16-y1, x0,16-y1, x0,16-y0, x1,16-y0}; memcpy(t,a,sizeof t); break; }
        case 3: { int a[8] = {z1,16-y1, z0,16-y1, z0,16-y0, z1,16-y0}; memcpy(t,a,sizeof t); break; }
        case 4: { int a[8] = {z1,x0, z0,x0, z0,x1, z1,x1}; memcpy(t,a,sizeof t); break; }
        case 5: { int a[8] = {16-x0,16-y1, 16-x1,16-y1, 16-x1,16-y0, 16-x0,16-y0}; memcpy(t,a,sizeof t); break; }
        default: { int a[8] = {0,0,0,16,16,16,16,0}; memcpy(t,a,sizeof t); break; }
    }
    // Per-corner UV in 0..16 → atlas
    float bu0,bv0,bu1,bv1;
    Texture::TileUV(tu, tv, bu0, bv0, bu1, bv1);
    const float du = (bu1 - bu0) / 16.f;
    const float dv = (bv1 - bv0) / 16.f;
    for (int i = 0; i < 4; ++i) {
        uv[i*2]   = bu0 + t[i*2] * du;
        uv[i*2+1] = bv0 + t[i*2+1] * dv;
    }
    u0 = uv[0]; v0 = uv[1]; u1 = uv[4]; v1 = uv[5];
}

// Emit one face of a 1/128 box at cell (fx,fy,fz). ourFace selects which side.
// Uses cropped per-corner UVs from BoxCropUV.
inline void EmitBoxOurFace(MeshBuffer& out, float fx, float fy, float fz,
                           const int* b, int ourFace, const float uv[8], uint32_t col) {
    const float s = 1.f / 128.f;
    float x0 = fx + b[0]*s, y0 = fy + b[1]*s, z0 = fz + b[2]*s;
    float x1 = fx + b[3]*s, y1 = fy + b[4]*s, z1 = fz + b[5]*s;
    PCT1Vertex v[4];
    auto set = [&](int i, float px, float py, float pz, int ui) {
        v[i].x = px; v[i].y = py; v[i].z = pz;
        v[i].color = col;
        v[i].u = uv[ui*2]; v[i].v = uv[ui*2+1];
    };
    // Corner order matches BoxFace / BoxUV pairing
    switch (ourFace) {
        case 0: // +X at x1 — bin face 0
            set(0,x1,y1,z0,0); set(1,x1,y1,z1,1); set(2,x1,y0,z1,2); set(3,x1,y0,z0,3); break;
        case 2: // +Y at y1 — bin 1
            set(0,x0,y1,z0,0); set(1,x0,y1,z1,1); set(2,x1,y1,z1,2); set(3,x1,y1,z0,3); break;
        case 4: // +Z at z1 — bin 2
            set(0,x1,y1,z1,0); set(1,x0,y1,z1,1); set(2,x0,y0,z1,2); set(3,x1,y0,z1,3); break;
        case 1: // -X at x0 — bin 3
            set(0,x0,y1,z1,0); set(1,x0,y1,z0,1); set(2,x0,y0,z0,2); set(3,x0,y0,z1,3); break;
        case 3: // -Y at y0 — bin 4
            set(0,x0,y0,z1,0); set(1,x0,y0,z0,1); set(2,x1,y0,z0,2); set(3,x1,y0,z1,3); break;
        case 5: // -Z at z0 — bin 5
            set(0,x0,y1,z0,0); set(1,x1,y1,z0,1); set(2,x1,y0,z0,2); set(3,x0,y0,z0,3); break;
        default: return;
    }
    out.PushQuad(v);
}

inline int OurToBin(int ourFace) {
    static const int m[6] = {0,3,1,4,2,5};
    return (ourFace >= 0 && ourFace < 6) ? m[ourFace] : 0;
}

// Lamp attach box in 1/128 (kiloblocks LampBox). w,h in 1/16.
inline void LampBox128(int* b, int attach, int w, int h) {
    if (w <= 0) w = 6;
    if (h <= 0) h = 6;
    if (w > 16) w = 16;
    if (h > 16) h = 16;
    const int lo = 0x40 - w * 4, hi = 0x40 + w * 4;
    for (int i = 0; i < 6; ++i) b[i] = 0;
    switch (attach) {
        case 0: b[0]=0; b[1]=lo; b[2]=lo; b[3]=h*8; b[4]=hi; b[5]=hi; break;
        case 1: b[1]=0; b[0]=lo; b[2]=lo; b[3]=hi; b[5]=hi; b[4]=h*8; break;
        case 2: b[2]=0; b[0]=lo; b[1]=lo; b[3]=hi; b[4]=hi; b[5]=h*8; break;
        case 3: b[3]=0x80; b[0]=0x80-h*8; b[1]=lo; b[2]=lo; b[4]=hi; b[5]=hi; break;
        case 4: b[4]=0x80; b[1]=0x80-h*8; b[0]=lo; b[2]=lo; b[3]=hi; b[5]=hi; break;
        case 5: b[5]=0x80; b[2]=0x80-h*8; b[0]=lo; b[1]=lo; b[3]=hi; b[4]=hi; break;
        default: b[0]=lo; b[1]=lo; b[2]=lo; b[3]=hi; b[4]=hi; b[5]=hi; break;
    }
}

// kCrossPos / kCanePos — 1/128, two quads (kiloblocks tables)
static const short kCrossPos[24] = {
    128,128,64,  0,128,64,  0,0,64,  128,0,64,
    64,128,128, 64,128,0,  64,0,0,   64,0,128
};
static const short kCanePos[24] = {
    128,128,128, 0,128,0,  0,0,0,   128,0,128,
    128,128,0,   0,128,128, 0,0,128, 128,0,0
};

// Door panel face from state&0xf (binary / kiloblocks)
static const int kDoorFaceBin[16] = {2,3,5,0, 2,3,5,0, 3,5,0,2, 0,2,3,5};

} // namespace

// AddCross @ 0x8d750 — exact kCrossPos (BMT1) / kCanePos (BMT4), full tile UV upright.
void RegionMesher::AddCross(MeshBuffer& out, int x, int y, int z,
                            const Material& mat, const LightMap* lights) {
    // Binary AddCross @ ghidra:
    //   BMT==1 → table A + PushTwoSidedQuads (count 2)
    //   else   → table B + PushQuads + PushBackQuads (count 2)
    // 1.3.3 plant crosses are diagonal (kCanePos). Axis-aligned kCrossPos is
    // not what the stock blocks use visually for BMT1.
    float u0, v0, u1, v1;
    Texture::TileUV((int)mat.raw[0x0e], (int)mat.raw[0x14], u0, v0, u1, v1);
    uint32_t col = FaceColor(lights, x, y, z, 2);
    // Origin: binary ((xt + x*16)*8, ...) = cell*128 + xt*8
    float fx = (float)x + (int8_t)mat.raw[0x09] / 16.f;
    float fy = (float)y + (int8_t)mat.raw[0x0a] / 16.f;
    float fz = (float)z + (int8_t)mat.raw[0x0b] / 16.f;
    const bool isBmt1 = (mat.prop01() == 1);
    // Both use diagonal plant layout; BMT4 can use same verts (binary table B
    // is the cane/diagonal sibling of table A).
    const short* pos = kCanePos;
    const float s = 1.f / 128.f;

    auto emitQuad = [&](const short* p, float uu0, float vv0, float uu1, float vv1, bool back) {
        PCT1Vertex v[4];
        // Forward: pos0(u1,v0), pos1(u0,v0), pos2(u0,v1), pos3(u1,v1)
        // Back:    pos1(u0,v0), pos0(u1,v0), pos3(u1,v1), pos2(u0,v1)
        int ord[4];
        float us[4], vs[4];
        if (!back) {
            ord[0]=0; ord[1]=1; ord[2]=2; ord[3]=3;
            us[0]=uu1; us[1]=uu0; us[2]=uu0; us[3]=uu1;
            vs[0]=vv0; vs[1]=vv0; vs[2]=vv1; vs[3]=vv1;
        } else {
            ord[0]=1; ord[1]=0; ord[2]=3; ord[3]=2;
            us[0]=uu0; us[1]=uu1; us[2]=uu1; us[3]=uu0;
            vs[0]=vv0; vs[1]=vv0; vs[2]=vv1; vs[3]=vv1;
        }
        for (int i = 0; i < 4; ++i) {
            int j = ord[i];
            v[i].x = fx + p[j*3+0]*s;
            v[i].y = fy + p[j*3+1]*s;
            v[i].z = fz + p[j*3+2]*s;
            v[i].color = col;
            v[i].u = us[i];
            v[i].v = vs[i];
        }
        out.PushQuad(v);
    };

    for (int q = 0; q < 2; ++q) {
        const short* p = pos + q * 12;
        if (isBmt1) {
            // PushTwoSidedQuads — both sides in one path (same UV as forward+back)
            emitQuad(p, u0, v0, u1, v1, false);
            emitQuad(p, u0, v0, u1, v1, true);
        } else {
            // BMT4: PushQuads then PushBackQuads (back swaps U endpoints)
            emitQuad(p, u0, v0, u1, v1, false);
            emitQuad(p, u1, v0, u0, v1, true); // PushBackQuads(u1,v0,u0,v1) pattern
        }
    }
}

void RegionMesher::AddTorch(MeshBuffer& out, GridData& grid, int x, int y, int z,
                            const Material& mat, const LightMap* lights) {
    int idx = grid.CoordToIndex(x, y, z);
    unsigned short st = (idx >= 0 && idx < (int)grid.cellStates.size()) ? grid.cellStates[idx] : 0;
    int face = st & 7;
    if (face < 0 || face > 7) face = 1;

    float tu0, tv0, tu1, tv1;
    Texture::TileUV((int)mat.raw[0x0e], (int)mat.raw[0x14], tu0, tv0, tu1, tv1);
    const float tileDu = tu1 - tu0;
    const float tileDv = tv1 - tv0;
    uint32_t col = FaceColor(lights, x, y, z, 2);

    // Geometry: 6 faces × 4 verts × (x,y,z) mesh units — orient 0..5
    static const short kGeom[6][6][4][3] = {
        // orient 0 XP wall @ 0x12eba0
        {
            {{40,104,56},{40,104,72},{8,24,72},{8,24,56}},
            {{24,104,56},{24,104,72},{40,104,72},{40,104,56}},
            {{40,104,72},{24,104,72},{-8,24,72},{8,24,72}},
            {{24,104,72},{24,104,56},{-8,24,56},{-8,24,72}},
            {{-8,24,72},{-8,24,56},{8,24,56},{8,24,72}},
            {{24,104,56},{40,104,56},{8,24,56},{-8,24,56}},
        },
        // orient 1 YP floor @ 0x12dd00
        {
            {{72,80,56},{72,80,72},{72,0,72},{72,0,56}},
            {{56,80,56},{56,80,72},{72,80,72},{72,80,56}},
            {{72,80,72},{56,80,72},{56,0,72},{72,0,72}},
            {{56,80,72},{56,80,56},{56,0,56},{56,0,72}},
            {{56,0,72},{56,0,56},{72,0,56},{72,0,72}},
            {{56,80,56},{72,80,56},{72,0,56},{56,0,56}},
        },
        // orient 2 ZP wall @ 0x12ec40
        {
            {{72,104,24},{72,104,40},{72,24,8},{72,24,-8}},
            {{56,104,24},{56,104,40},{72,104,40},{72,104,24}},
            {{72,104,40},{56,104,40},{56,24,8},{72,24,8}},
            {{56,104,40},{56,104,24},{56,24,-8},{56,24,8}},
            {{56,24,8},{56,24,-8},{72,24,-8},{72,24,8}},
            {{56,104,24},{72,104,24},{72,24,-8},{56,24,-8}},
        },
        // orient 3 XN wall @ 0x12ece0
        {
            {{104,104,56},{104,104,72},{136,24,72},{136,24,56}},
            {{88,104,56},{88,104,72},{104,104,72},{104,104,56}},
            {{104,104,72},{88,104,72},{120,24,72},{136,24,72}},
            {{88,104,72},{88,104,56},{120,24,56},{120,24,72}},
            {{120,24,72},{120,24,56},{136,24,56},{136,24,72}},
            {{88,104,56},{104,104,56},{136,24,56},{120,24,56}},
        },
        // orient 4 YN — same as floor
        {
            {{72,80,56},{72,80,72},{72,0,72},{72,0,56}},
            {{56,80,56},{56,80,72},{72,80,72},{72,80,56}},
            {{72,80,72},{56,80,72},{56,0,72},{72,0,72}},
            {{56,80,72},{56,80,56},{56,0,56},{56,0,72}},
            {{56,0,72},{56,0,56},{72,0,56},{72,0,72}},
            {{56,80,56},{72,80,56},{72,0,56},{56,0,56}},
        },
        // orient 5 ZN wall @ 0x12ed80
        {
            {{72,104,88},{72,104,104},{72,24,136},{72,24,120}},
            {{56,104,88},{56,104,104},{72,104,104},{72,104,88}},
            {{72,104,104},{56,104,104},{56,24,136},{72,24,136}},
            {{56,104,104},{56,104,88},{56,24,120},{56,24,136}},
            {{56,24,136},{56,24,120},{72,24,120},{72,24,136}},
            {{56,104,88},{72,104,88},{72,24,120},{56,24,120}},
        },
    };
    // UV char deltas ebx+0xccc — 6 faces × 4 verts × (u,v) in tile pixels
    static const int8_t kUV[6][4][2] = {
        {{9,6},{7,6},{7,16},{9,16}}, // side
        {{9,8},{7,8},{7,6},{9,6}},   // top
        {{9,6},{7,6},{7,16},{9,16}},
        {{9,6},{7,6},{7,16},{9,16}},
        {{9,16},{7,16},{7,14},{9,14}}, // bottom
        {{9,6},{7,6},{7,16},{9,16}},
    };

    int orient = face;
    if (orient > 5) orient = 1; // 6,7 → floor table

    const float inv = 1.f / 128.f;
    const float ox = (float)x, oy = (float)y, oz = (float)z;
    PCT1Vertex q[4];
    for (int fi = 0; fi < 6; ++fi) {
        for (int vi = 0; vi < 4; ++vi) {
            float px = ox + (float)kGeom[orient][fi][vi][0] * inv;
            float py = oy + (float)kGeom[orient][fi][vi][1] * inv;
            float pz = oz + (float)kGeom[orient][fi][vi][2] * inv;
            // char UV is absolute pixel within 16×16 tile
            float u = tu0 + ((float)kUV[fi][vi][0] / 16.f) * tileDu;
            float v = tv0 + ((float)kUV[fi][vi][1] / 16.f) * tileDv;
            q[vi] = {px, py, pz, col, u, v};
        }
        out.PushQuad(q);
    }
}


// AddLadder @ 0x8dc50 / kiloblocks GridData::AddLadder
// state&7 = attach face. Support neighbour is OPPOSITE that face:
//   face 0 → support at (x-1), plane at low-x of ladder cell (+1/128)
//   face 3 → support at (x+1), plane at high-x
//   face 2 → support at (z-1), plane at low-z
//   face 5 → support at (z+1), plane at high-z
// Y/UV crop to support BH when BMT0 height∈[1,15]; stairs get half-step crop.
void RegionMesher::AddLadder(MeshBuffer& out, GridData& grid, int x, int y, int z,
                             const Material& mat, const LightMap* lights) {
    int idx = grid.CoordToIndex(x, y, z);
    unsigned short st = (idx >= 0 && idx < (int)grid.cellStates.size()) ? grid.cellStates[idx] : 0;
    int face = st & 7; // binary 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN
    if (face != 0 && face != 2 && face != 3 && face != 5) return;

    // kFacePos in 1/128 cell units (binary)
    static const short kFacePos[6][12] = {
        {128,128,0, 128,128,128, 128,0,128, 128,0,0},       // XP
        {0,128,0, 0,128,128, 128,128,128, 128,128,0},       // YP
        {128,128,128, 0,128,128, 0,0,128, 128,0,128},       // ZP
        {0,128,128, 0,128,0, 0,0,0, 0,0,128},               // XN
        {0,0,128, 0,0,0, 128,0,0, 128,0,128},               // YN
        {0,128,0, 128,128,0, 128,0,0, 0,0,0}                // ZN
    };

    // Support cell — MUST match kiloblocks (face 0 → x-1), not inverted.
    int nx = x, nz = z;
    int lightOur = 0;
    switch (face) {
        case 0: nx = x - 1; lightOur = 0; break;
        case 3: nx = x + 1; lightOur = 1; break;
        case 2: nz = z - 1; lightOur = 4; break;
        case 5: nz = z + 1; lightOur = 5; break;
        default: return;
    }
    uint32_t col = FaceColor(lights, x, y, z, lightOur);

    float u0, v0, u1, v1;
    // ZP tile UVs (mat Uzp/Vzp) — kiloblocks m.u[2]/v[2]
    Texture::TileUV((int)mat.raw[0x0e], (int)mat.raw[0x14], u0, v0, u1, v1);

    int nidx = grid.CoordToIndex(nx, y, nz);
    const Material* nm = (nidx >= 0) ? grid.GetMaterial((int)grid.cellTypes[nidx]) : nullptr;
    unsigned short ns = (nidx >= 0 && nidx < (int)grid.cellStates.size())
                            ? grid.cellStates[nidx] : 0;

    short local[12];
    const short* pos = kFacePos[face];
    bool cropped = false;

    // Stairs support (kiloblocks AddLadder + kStairsBackFace):
    //   dir = (state+2)&3  — same decode as our BMT6 mesh
    //   kStairsBackFace[dir] = {2,3,5,0} is the FULL-height rear face
    //   side/front faces use stepped half geometry; back stays full 0..1
    // Old bug: any (state&3)!=0 forced half crop on EVERY face, so a ladder on
    // the full rear of stairs still rendered as BH=8.
    if (nm && nm->prop01() == 6) {
        int dir = (int)((ns + 2) & 3);
        static const int kStairsBackFace[4] = {2, 3, 5, 0};
        const bool isBack = (face == kStairsBackFace[dir]);
        const bool upper = (ns & 4) != 0;
        if (isBack) {
            // Full-height plane — no Y crop, full UV
            cropped = false;
        } else if (!upper) {
            // Lower stairs, side/front: half height (step riser band)
            memcpy(local, pos, sizeof local);
            for (int i = 1; i < 12; i += 3)
                if (local[i] != 0) local[i] = 64;
            float mid = v0 + (v1 - v0) * 0.5f;
            v0 = mid;
            pos = local;
            cropped = true;
        } else {
            // Upper stairs, side/front: upper half
            memcpy(local, pos, sizeof local);
            for (int i = 1; i < 12; i += 3)
                if (local[i] == 0) local[i] = 64;
            float mid = v0 + (v1 - v0) * 0.5f;
            v1 = mid;
            pos = local;
            cropped = true;
        }
    } else if (nm && nm->prop01() == 0) {
        // Partial BH slab/block — kiloblocks: if (h-1u < 15u) crop Y + UV
        int ht = (int)nm->height();
        if (ht > 0 && ht < 16) {
            memcpy(local, pos, sizeof local);
            if (!(ns & 4)) {
                for (int i = 1; i < 12; i += 3)
                    if (local[i] != 0) local[i] = (short)(ht * 8);
                // v0 moves toward v1 by ht/16 of the tile
                float frac = (float)ht / 16.f;
                v0 = v1 + (v0 - v1) * frac;
            } else {
                for (int i = 1; i < 12; i += 3)
                    if (local[i] == 0) local[i] = (short)((16 - ht) * 8);
                float frac = (float)ht / 16.f;
                v1 = v0 + (v1 - v0) * frac;
            }
            pos = local;
            cropped = true;
        }
    }
    // Support missing / wrong BMT: still draw full-height two-sided so the ladder
    // is visible if an old save placed it illegally; placement now rejects those.

    const float s = 1.f / 128.f;
    float xbase = (float)x, ybase = (float)y, zbase = (float)z;
    float px0, pz0, px1, pz1;
    switch (face) {
        case 0:
            px0 = xbase + 1.f / 128.f; px1 = px0;
            pz0 = zbase; pz1 = zbase + 1.f;
            break;
        case 3:
            px0 = xbase + 1.f - 1.f / 128.f; px1 = px0;
            pz0 = zbase; pz1 = zbase + 1.f;
            break;
        case 2:
            pz0 = zbase + 1.f / 128.f; pz1 = pz0;
            px0 = xbase; px1 = xbase + 1.f;
            break;
        default:
            pz0 = zbase + 1.f - 1.f / 128.f; pz1 = pz0;
            px0 = xbase; px1 = xbase + 1.f;
            break;
    }
    float ymin = 1e9f, ymax = -1e9f;
    for (int i = 1; i < 12; i += 3) {
        float yy = pos[i] * s;
        if (yy < ymin) ymin = yy;
        if (yy > ymax) ymax = yy;
    }
    float yBot = ybase + ymin;
    float yTop = ybase + ymax;
    (void)cropped;

    // ALWAYS two-sided. Solid layers render with GL_CULL_FACE enabled
    // (GLApplication); single-sided ladders disappeared for some face
    // orientations (adjacent corner faces especially) when the primary winding
    // faced into the support. Opposite faces could still be visible from one
    // side of a pillar; adjacent faces on an L-corner both vanished more often.
    // kiloblocks uses single-sided only for solid support with correct winding;
    // two-sided is correct, cheap, and matches torch/cross path robustness.
    auto emit = [&](bool back) {
        PCT1Vertex v[4];
        float cx[4], cy[4], cz[4];
        // Primary winding faces OUT of the support (into the ladder cell / player).
        // face 0 (support -X): outward = +X → CCW when viewed from +X
        // face 3 (support +X): outward = -X
        // face 2 (support -Z): outward = +Z
        // face 5 (support +Z): outward = -Z
        if (face == 0) {
            // viewed from +X: left=-Z, right=+Z? Standard: looking +X from -X side
            // For view from inside ladder cell (+X of plane): order bottom-left etc.
            // Use: (z0,yTop), (z1,yTop), (z1,yBot), (z0,yBot) — flip if back.
            float xf = px0;
            cx[0]=xf; cy[0]=yTop; cz[0]=pz0;
            cx[1]=xf; cy[1]=yTop; cz[1]=pz1;
            cx[2]=xf; cy[2]=yBot; cz[2]=pz1;
            cx[3]=xf; cy[3]=yBot; cz[3]=pz0;
        } else if (face == 3) {
            float xf = px0;
            // opposite order so outward is -X
            cx[0]=xf; cy[0]=yTop; cz[0]=pz1;
            cx[1]=xf; cy[1]=yTop; cz[1]=pz0;
            cx[2]=xf; cy[2]=yBot; cz[2]=pz0;
            cx[3]=xf; cy[3]=yBot; cz[3]=pz1;
        } else if (face == 2) {
            float zf = pz0;
            cx[0]=px1; cy[0]=yTop; cz[0]=zf;
            cx[1]=px0; cy[1]=yTop; cz[1]=zf;
            cx[2]=px0; cy[2]=yBot; cz[2]=zf;
            cx[3]=px1; cy[3]=yBot; cz[3]=zf;
        } else { // face 5
            float zf = pz0;
            cx[0]=px0; cy[0]=yTop; cz[0]=zf;
            cx[1]=px1; cy[1]=yTop; cz[1]=zf;
            cx[2]=px1; cy[2]=yBot; cz[2]=zf;
            cx[3]=px0; cy[3]=yBot; cz[3]=zf;
        }
        int ord[4] = {0, 1, 2, 3};
        float us[4] = {u1, u0, u0, u1};
        float vs[4] = {v0, v0, v1, v1};
        if (back) {
            ord[0]=1; ord[1]=0; ord[2]=3; ord[3]=2;
            us[0]=u0; us[1]=u1; us[2]=u1; us[3]=u0;
        }
        for (int i = 0; i < 4; ++i) {
            int j = ord[i];
            v[i].x = cx[j]; v[i].y = cy[j]; v[i].z = cz[j];
            v[i].color = col; v[i].u = us[i]; v[i].v = vs[i];
        }
        out.PushQuad(v);
    };
    emit(false);
    emit(true);
}


static bool CanFenceConnect(const Material* m) {
    if (!m) return false;
    uint8_t bmt = m->prop01();
    if (bmt == 5 || bmt == 9) return true;
    if (bmt != 0) return false;
    if (m->prop02() != 0) return false;
    if (!m->col()) return false;
    uint8_t bh = m->height();
    return bh == 0 || bh == 0x10;
}

void RegionMesher::AddBlockFace(MeshBuffer& out, GridData& grid, int x, int y, int z,
                                const Material& mat, int ourFace, int needFlags,
                                const LightMap* lights) {
    (void)needFlags;
    int idx = grid.CoordToIndex(x, y, z);
    unsigned short st = (idx >= 0 && idx < (int)grid.cellStates.size()) ? grid.cellStates[idx] : 0;
    uint8_t cls = mat.prop01();
    uint32_t col = FaceColor(lights, x, y, z, ourFace);
    float fx = (float)x, fy = (float)y, fz = (float)z;
    int binFace = OurToBin(ourFace);

    auto emitBox = [&](const int* b) {
        float uv[8];
        float u0,v0,u1,v1;
        BoxCropUV(mat, binFace, b, u0, v0, u1, v1, uv);
        EmitBoxOurFace(out, fx, fy, fz, b, ourFace, uv, col);
    };

    // ---- BMT 0 solid / slab — UVR applies for full and partial (BH=9 + UVR=3)
    if (cls == 0) {
        int ht = (int)mat.height();
        if (ht <= 0 || ht > 16) ht = 16;
        const bool upside = (st & 4) != 0;
        const uint8_t uvr = mat.uvr();
        int uvRot = 0;
        if ((uvr & 2) != 0 && (ourFace == 2 || ourFace == 3))
            uvRot = UvrTableFacing((int)st & 3, uvr) | 4;

        if (ht >= 16) {
            float u0,v0,u1,v1;
            FaceUV(mat, ourFace, u0, v0, u1, v1, st);
            EmitFace(out, x, y, z, ourFace, u0, v0, u1, v1, col, uvRot);
        } else {
            // Partial height: same UVR tile pick as full, crop V on side faces
            int b[6] = {0, 0, 0, 128, 128, 128};
            if (!upside) b[4] = ht * 8;
            else b[1] = (16 - ht) * 8;

            float u0,v0,u1,v1;
            FaceUV(mat, ourFace, u0, v0, u1, v1, st);
            // Side faces: crop V to height fraction (binary v/v1 adjust)
            int bf = binFace;
            if (bf != 1 && bf != 4) {
                float frac = ht / 16.f;
                if (!upside) {
                    // keep bottom of tile
                    float nv0 = v1 + (v0 - v1) * frac;
                    v0 = nv0;
                } else {
                    float nv1 = v0 + (v1 - v0) * frac;
                    v1 = nv1;
                }
            }
            // Emit via axis face so UVR&2 Y-rotation still applies on slab tops
            float y0 = fy + b[1] / 128.f, y1 = fy + b[4] / 128.f;
            // Partial side faces: EmitAxisFace corner order can mirror U vs full
            // cube EmitFace for XP/XN/ZP/ZN — swap U so UVR front/back match EXPS.
            if (bf != 1 && bf != 4 && (uvr & 1) != 0) {
                float t = u0; u0 = u1; u1 = t;
            }
            EmitAxisFace(out, fx, y0, fz, fx + 1.f, y1, fz + 1.f,
                         ourFace, u0, v0, u1, v1, col, uvRot);
        }
        return;
    }

    // ---- BMT 5 fence: post 6..10/16 + rails; emit complete model once (ourFace==0)
    if (cls == 5) {
        if (ourFace != 0) return; // avoid 6× duplicate
        auto neigh = [&](int nx, int ny, int nz) {
            int ni = grid.CoordToIndex(nx, ny, nz);
            if (ni < 0) return false;
            unsigned char nt = grid.cellTypes[ni];
            return nt != 0 && CanFenceConnect(grid.GetMaterial((int)nt));
        };
        auto emitAllFaces = [&](const int* b) {
            for (int of = 0; of < 6; ++of) {
                int bf = OurToBin(of);
                float uv[8], u0, v0, u1, v1;
                BoxCropUV(mat, bf, b, u0, v0, u1, v1, uv);
                uint32_t c = FaceColor(lights, x, y, z, of);
                EmitBoxOurFace(out, fx, fy, fz, b, of, uv, c);
            }
        };
        // Post thickness 4/16 (6..10) — 48..80 in 1/128
        const int post[6] = {48, 0, 48, 80, 128, 80};
        emitAllFaces(post);
        bool xp = neigh(x+1,y,z) || (st & 1);
        bool xn = neigh(x-1,y,z) || (st & 4);
        bool zp = neigh(x,y,z+1) || (st & 2);
        bool zn = neigh(x,y,z-1) || (st & 8);
        for (int bar = 0; bar < 2; ++bar) {
            int y0 = (bar == 0) ? 48 : 96;
            int y1 = (bar == 0) ? 72 : 120;
            if (xp) { int b[6] = {80, y0, 48, 128, y1, 80}; emitAllFaces(b); }
            if (xn) { int b[6] = {0, y0, 48, 48, y1, 80}; emitAllFaces(b); }
            if (zp) { int b[6] = {48, y0, 80, 80, y1, 128}; emitAllFaces(b); }
            if (zn) { int b[6] = {48, y0, 0, 80, y1, 48}; emitAllFaces(b); }
        }
        return;
    }

    // ---- BMT 6 stairs ----
    // Emit whole model once (like door/fence). Per-face AddMesh calls would
    // drop the inner riser whenever NeedFace culled that axis against a neighbour.
    // EXPS state&3 → geometry via +2 (kStairsBackFace / prior host map).
    if (cls == 6) {
        if (ourFace != 0) return;
        int dir = (st + 2) & 3;
        bool upper = (st & 4) != 0;
        int low[6] = {0, 0, 0, 128, 64, 128};
        int high[6] = {0, 64, 0, 128, 128, 128};
        if (upper) {
            low[1] = 64; low[4] = 128;
            high[1] = 0; high[4] = 64;
        }
        // Internal: 0=+Z 1=−X 2=−Z 3=+X high
        if (dir == 0)      { high[2] = 64; high[5] = 128; }
        else if (dir == 1) { high[0] = 0;  high[3] = 64; }
        else if (dir == 2) { high[2] = 0;  high[5] = 64; }
        else               { high[0] = 64; high[3] = 128; }

        // Outer faces gated by NeedFace; interior step faces always drawn.
        // ourFace map: 0=+X 1=-X 2=+Y 3=-Y 4=+Z 5=-Z
        // Inward (riser) face of high box = opposite of high direction:
        // dir0 +Z → riser -Z(5); dir1 -X → +X(0); dir2 -Z → +Z(4); dir3 +X → -X(1)
        static const int kRiserOur[4] = { 5, 0, 4, 1 };
        const int riser = kRiserOur[dir & 3];

        auto emitOne = [&](const int* b, int of) {
            float uv[8], u0, v0, u1, v1;
            int bf = OurToBin(of);
            BoxCropUV(mat, bf, b, u0, v0, u1, v1, uv);
            uint32_t c = FaceColor(lights, x, y, z, of);
            EmitBoxOurFace(out, fx, fy, fz, b, of, uv, c);
        };

        for (int of = 0; of < 6; ++of) {
            int nf = NeedFace(grid, x, y, z, of);
            if (nf != 0) {
                emitOne(low, of);
                emitOne(high, of);
            }
        }
        // Always: riser (inner vertical) + mid tread plane
        emitOne(high, riser);
        if (!upper)
            emitOne(low, 2); // top of lower step
        else
            emitOne(high, 3); // bottom of upper step (mid plane)
        return;
    }

    // ---- BMT 7 door — panel swings via kDoorFace[st&0xf]; UV rotates on open
    if (cls == 7) {
        if (ourFace != 0) return;
        // cfg = st&0xf encodes facing + hinge(bit4) + open(bit8)
        int panelBin = kDoorFaceBin[st & 0xf];
        const int th = 24;
        int b[6] = {0, 0, 0, 128, 128, 128};
        switch (panelBin) {
            case 0: b[0] = 128 - th; b[3] = 128; break; // XP
            case 3: b[0] = 0; b[3] = th; break;         // XN
            case 2: b[2] = 128 - th; b[5] = 128; break; // ZP
            case 5: b[2] = 0; b[5] = th; break;         // ZN
            default: break;
        }
        // kiloblocks: r = dir; if open: r = hinge ? dir+1 : dir+3
        int dir = st & 3;
        int r = dir;
        if (st & 8)
            r = (st & 4) ? ((dir + 1) & 3) : ((dir + 3) & 3);
        for (int of = 0; of < 6; ++of) {
            int bf = OurToBin(of);
            int matBin = kUvrFaceTable[r][bf];
            float uv[8];
            int tu = (int)mat.uFace(matBin);
            int tv = (int)mat.vFace(matBin);
            auto d8 = [](int v) { return v / 8; };
            int x0 = d8(b[0]), y0 = d8(b[1]), z0 = d8(b[2]);
            int x1 = d8(b[3]), y1 = d8(b[4]), z1 = d8(b[5]);
            int t[8];
            switch (bf) {
                case 0: { int a[8] = {16-z0,16-y1,16-z1,16-y1,16-z1,16-y0,16-z0,16-y0}; memcpy(t,a,sizeof t); break; }
                case 1: { int a[8] = {16-z0,x0,16-z1,x0,16-z1,x1,16-z0,x1}; memcpy(t,a,sizeof t); break; }
                case 2: { int a[8] = {x1,16-y1,x0,16-y1,x0,16-y0,x1,16-y0}; memcpy(t,a,sizeof t); break; }
                case 3: { int a[8] = {z1,16-y1,z0,16-y1,z0,16-y0,z1,16-y0}; memcpy(t,a,sizeof t); break; }
                case 4: { int a[8] = {z1,x0,z0,x0,z0,x1,z1,x1}; memcpy(t,a,sizeof t); break; }
                default:{ int a[8] = {16-x0,16-y1,16-x1,16-y1,16-x1,16-y0,16-x0,16-y0}; memcpy(t,a,sizeof t); break; }
            }
            float bu0,bv0,bu1,bv1;
            Texture::TileUV(tu, tv, bu0, bv0, bu1, bv1);
            float du = (bu1-bu0)/16.f, dv = (bv1-bv0)/16.f;
            for (int i = 0; i < 4; ++i) {
                uv[i*2]   = bu0 + t[i*2] * du;
                uv[i*2+1] = bv0 + t[i*2+1] * dv;
            }
            uint32_t c = FaceColor(lights, x, y, z, of);
            EmitBoxOurFace(out, fx, fy, fz, b, of, uv, c);
        }
        return;
    }

    // ---- BMT 8 lamp ----
    // emitBox() only draws the caller's ourFace; AddMesh invokes this once with
    // face 0, so only +X appeared. Emit the full attach box on all six sides.
    if (cls == 8) {
        int attach = st & 7;
        int w = (int)mat.sizeW();
        int h = (int)mat.sizeH();
        int b[6];
        LampBox128(b, attach, w, h);
        for (int of = 0; of < 6; ++of) {
            int bf = OurToBin(of);
            float uv[8], u0, v0, u1, v1;
            BoxCropUV(mat, bf, b, u0, v0, u1, v1, uv);
            uint32_t c = FaceColor(lights, x, y, z, of);
            EmitBoxOurFace(out, fx, fy, fz, b, of, uv, c);
        }
        return;
    }

    // ---- BMT 9 fence gate — kiloblocks AddGateFace (GridDataShapes.cpp)
    // Units 1/128. bit0=axis (0: posts on ±X; 1: posts on ±Z), bit1=open, bit2=open side.
    // Closed is NOT a solid panel: posts + top/bottom rails + centre bar → two holes.
    if (cls == 9) {
        if (ourFace != 0) return;
        auto emitAll = [&](int x0, int y0, int z0, int x1, int y1, int z1) {
            int b[6] = {x0, y0, z0, x1, y1, z1};
            for (int of = 0; of < 6; ++of) {
                int bf = OurToBin(of);
                float uv[8], u0, v0, u1, v1;
                BoxCropUV(mat, bf, b, u0, v0, u1, v1, uv);
                uint32_t c = FaceColor(lights, x, y, z, of);
                EmitBoxOurFace(out, fx, fy, fz, b, of, uv, c);
            }
        };
        const bool axisZ = (st & 1) != 0;
        const bool open = (st & 2) != 0;
        const bool side = (st & 4) != 0; // lo = !side in kiloblocks

        // Posts (thick edge beams) — always
        if (!axisZ) {
            emitAll(0x70, 0, 0x38, 0x80, 0x80, 0x48); // +X post
            emitAll(0, 0, 0x38, 0x10, 0x80, 0x48);    // -X post
        } else {
            emitAll(0x38, 0, 0x70, 0x48, 0x80, 0x80); // +Z post
            emitAll(0x38, 0, 0, 0x48, 0x80, 0x10);    // -Z post
        }

        if (open) {
            // Wings at posts + short rails (kiloblocks open branch)
            const int a0 = side ? 0x68 : 8, a1 = side ? 0x78 : 0x18;
            const int r0 = side ? 0x48 : 0x18, r1 = side ? 0x68 : 0x38;
            if (!axisZ) {
                emitAll(0, 0x10, a0, 0x10, 0x80, a1);
                emitAll(0, 0x10, r0, 0x10, 0x20, r1);
                emitAll(0, 0x70, r0, 0x10, 0x80, r1);
                emitAll(0x70, 0x10, a0, 0x80, 0x80, a1);
                emitAll(0x70, 0x10, r0, 0x80, 0x20, r1);
                emitAll(0x70, 0x70, r0, 0x80, 0x80, r1);
            } else {
                emitAll(a0, 0x10, 0x70, a1, 0x80, 0x80);
                emitAll(r0, 0x10, 0x70, r1, 0x20, 0x80);
                emitAll(r0, 0x70, 0x70, r1, 0x80, 0x80);
                emitAll(a0, 0x10, 0, a1, 0x80, 0x10);
                emitAll(r0, 0x10, 0, r1, 0x20, 0x10);
                emitAll(r0, 0x70, 0, r1, 0x80, 0x10);
            }
        } else {
            // Closed: centre bar + top/bottom rails between posts (holes left/right)
            // kiloblocks: middle 0x30..0x50 × 0x20..0x70; rails 0x10..0x70 at y 0x10..0x20
            // and 0x70..0x80.
            if (!axisZ) {
                emitAll(0x30, 0x20, 0x38, 0x50, 0x70, 0x48); // vertical centre bar
                emitAll(0x10, 0x10, 0x38, 0x70, 0x20, 0x48); // bottom rail
                emitAll(0x10, 0x70, 0x38, 0x70, 0x80, 0x48); // top rail
            } else {
                emitAll(0x38, 0x20, 0x30, 0x48, 0x70, 0x50); // centre bar
                emitAll(0x38, 0x10, 0x10, 0x48, 0x20, 0x70); // bottom rail
                emitAll(0x38, 0x70, 0x10, 0x48, 0x80, 0x70); // top rail
            }
        }
        return;
    }

    // ---- BMT 10 trapdoor — EXPS facing decode (state+2)&3 like stairs
    if (cls == 10) {
        if (ourFace != 0) return;
        int facing = (st + 2) & 3;
        bool open = (st & 8) != 0;
        bool top = (st & 4) != 0;
        const int th = 24;
        int b[6] = {0, 0, 0, 128, 128, 128};
        if (!open) {
            if (top) { b[1] = 128 - th; b[4] = 128; }
            else { b[1] = 0; b[4] = th; }
        } else {
            // open toward facing (after EXPS decode)
            if (facing == 0)      { b[2] = 128 - th; b[5] = 128; }
            else if (facing == 1) { b[0] = 0; b[3] = th; }
            else if (facing == 2) { b[2] = 0; b[5] = th; }
            else                  { b[0] = 128 - th; b[3] = 128; }
            b[1] = 0; b[4] = 128;
        }
        for (int of = 0; of < 6; ++of) {
            int bf = OurToBin(of);
            float uv[8], u0, v0, u1, v1;
            BoxCropUV(mat, bf, b, u0, v0, u1, v1, uv);
            uint32_t c = FaceColor(lights, x, y, z, of);
            EmitBoxOurFace(out, fx, fy, fz, b, of, uv, c);
        }
        return;
    }

    // Fallback
    float u0,v0,u1,v1;
    FaceUV(mat, ourFace, u0, v0, u1, v1, st);
    EmitFace(out, x, y, z, ourFace, u0, v0, u1, v1, col);
}


// ---------------------------------------------------------------------------
// AddWaterFace — binary/kiloblocks: corner heights + kFlowUV distortion on YP,
// dual-sided top, still vs flowing layer selection by flow direction.
// Face order matches our mesher: 0=XP 1=XN 2=YP 3=YN 4=ZP 5=ZN
// (binary AddWaterFace uses 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN — mapped in caller).
// ---------------------------------------------------------------------------
// int8_t: plain char is often unsigned on ARM NDK → -64 etc. fail -Wc++11-narrowing
static const int8_t kFlowUV[16][8] = {
    {64, -64, -64, -64, -64, 64, 64, 64},   {34, -83, -83, -34, -34, 83, 83, 34},
    {0, -90, -90, 0, 0, 90, 90, 0},         {-34, -83, -83, 34, 34, 83, 83, -34},
    {-64, -64, -63, 64, 64, 63, 64, -64},   {-83, -34, -34, 83, 83, 34, 34, -83},
    {-90, 0, 0, 90, 90, 0, 0, -90},         {-83, 34, 34, 83, 83, -34, -34, -83},
    {-63, 64, 64, 63, 63, -64, -64, -63},   {-34, 83, 83, 34, 34, -83, -83, -34},
    {0, 90, 90, 0, 0, -90, -90, 0},         {34, 83, 83, -34, -34, -83, -83, 34},
    {64, 64, 64, -64, -64, -64, -64, 64},   {83, 34, 34, -83, -83, -34, -34, 83},
    {90, 0, 0, -90, -90, 0, 0, 90},         {83, -34, -34, -83, -83, 34, 34, 83}
};

void RegionMesher::EmitWaterFace(GridData& grid, MeshBuffer& out, int x, int y, int z, int face,
                                 float /*u0*/, float /*v0*/, float /*u1*/, float /*v1*/,
                                 uint32_t color) {
    float h00 = WaterCornerHeight(grid, x, y, z, 0, 0);
    float h10 = WaterCornerHeight(grid, x, y, z, 1, 0);
    float h01 = WaterCornerHeight(grid, x, y, z, 0, 1);
    float h11 = WaterCornerHeight(grid, x, y, z, 1, 1);
    float selfH = WaterHeightFrac(grid, x, y, z);
    if (selfH <= 0.f && h00 <= 0.f && h10 <= 0.f && h01 <= 0.f && h11 <= 0.f)
        return;

    // Binary AddWaterFace: bottom = MinWaterHeight(self)*8 / 128
    float bottom = 0.f;
    {
        int idx = grid.CoordToIndex(x, y, z);
        if (idx >= 0 && !grid.materials.empty() && idx < (int)grid.cellTypes.size()) {
            unsigned char ty = grid.cellTypes[idx];
            if (ty < grid.materials.size()) {
                unsigned short st = grid.cellStates[idx];
                int mh = GridData::MinWaterHeight(
                    grid.materials[ty].raw[1], grid.materials[ty].raw[3], st);
                bottom = (float)(mh * 8) * 0.0078125f;
            }
        }
    }

    // Flow-direction UV for top face (binary uses signed char offsets /64)
    int flowDir = grid.GetWaterFlowDirection(x, y, z);
    float fu[4], fv[4];
    if (flowDir >= 0 && flowDir < 16) {
        // kFlowUV layout: pairs (u,v) for corners 0..3 in binary order
        // corners: 0=(x0,z0), 1=(x0,z1), 2=(x1,z1), 3=(x1,z0)
        const int8_t* uv = kFlowUV[flowDir];
        // Map to 0..1 centred: offset/64 + 0.5-ish; binary uses 0x40 base = 64
        auto toU = [](int c) { return 0.5f + (float)c / 128.f; };
        auto toV = [](int c) { return 0.5f + (float)c / 128.f; };
        // uv[0,1]=c0, [2,3]=c1, [4,5]=c2, [6,7]=c3
        fu[0] = toU(uv[0]); fv[0] = toV(uv[1]);
        fu[1] = toU(uv[2]); fv[1] = toV(uv[3]);
        fu[2] = toU(uv[4]); fv[2] = toV(uv[5]);
        fu[3] = toU(uv[6]); fv[3] = toV(uv[7]);
    } else {
        // still — axis-aligned full tile
        fu[0]=0.f; fv[0]=1.f; fu[1]=0.f; fv[1]=0.f;
        fu[2]=1.f; fv[2]=0.f; fu[3]=1.f; fv[3]=1.f;
    }

    PCT1Vertex v[4];
    auto set = [&](int i, float px, float py, float pz, float u, float vv) {
        v[i].x = px; v[i].y = py; v[i].z = pz;
        v[i].color = color; v[i].u = u; v[i].v = vv;
    };
    float fx = (float)x, fy = (float)y, fz = (float)z;
    auto push = [&]() { out.PushQuad(v); };

    // Side UV: V scales with height so texture compresses with water level
    auto sideUV = [&](float topA, float topB, float& uA, float& vA, float& uB, float& vB,
                      float& uC, float& vC, float& uD, float& vD) {
        uA = 0.f;  vA = 1.f - topA;
        uB = 1.f;  vB = 1.f - topB;
        uC = 1.f;  vC = 1.f;
        uD = 0.f;  vD = 1.f;
    };

    // kiloblocks AddWaterFace: covered (liquid above) + side neighbour liquid → dual slab
    auto isWaterYP = [&]() -> bool {
        int a = grid.CoordToIndex(x, y, z);
        int b = grid.CoordToIndex(x, y + 1, z);
        if (a < 0 || b < 0) return false;
        if (a >= (int)grid.cellStates.size() || b >= (int)grid.cellStates.size()) return false;
        unsigned short sa = grid.cellStates[a], sb = grid.cellStates[b];
        bool same = ((sa & 0x2000) && (sb & 0x2000)) ||
            (((sa & 0x3c0) && !(sa & 0x2000)) && ((sb & 0x3c0) && !(sb & 0x2000)));
        if (!same) return false;
        return (grid.IsFlowAllowed(a, GridData::FlowYP) &
                grid.IsFlowAllowed(b, GridData::FlowYN)) != 0;
    };
    auto isLiqNeighbor = [&](int nx, int ny, int nz) -> bool {
        int i = grid.CoordToIndex(nx, ny, nz);
        int self = grid.CoordToIndex(x, y, z);
        if (i < 0 || self < 0) return false;
        if (i >= (int)grid.cellStates.size() || self >= (int)grid.cellStates.size()) return false;
        unsigned short s = grid.cellStates[i];
        unsigned short ss = grid.cellStates[self];
        bool selfW = (ss & 0x2000) != 0;
        if (selfW) return (s & 0x2000) != 0;
        return (s & 0x3c0) != 0 && (s & 0x2000) == 0;
    };
    const bool covered = isWaterYP();

    switch (face) {
        case 0: { // XP
            float t0, t1, b0, b1;
            if (!covered) {
                t0 = fy + h10; t1 = fy + h11;
                b0 = b1 = fy + bottom;
            } else if (isLiqNeighbor(x + 1, y, z)) {
                t0 = t1 = fy + 1.f;
                b0 = fy + h10; b1 = fy + h11;
            } else {
                t0 = t1 = fy + 1.f;
                b0 = b1 = fy + bottom;
            }
            float ua,va,ub,vb,uc,vc,ud,vd;
            sideUV(t0 - fy, t1 - fy, ua,va, ub,vb, uc,vc, ud,vd);
            set(0, fx+1, b1, fz+1, uc, vc); set(1, fx+1, t1, fz+1, ub, vb);
            set(2, fx+1, t0, fz,   ua, va); set(3, fx+1, b0, fz,   ud, vd);
            push(); break;
        }
        case 1: { // XN
            float t0, t1, b0, b1;
            if (!covered) {
                t0 = fy + h01; t1 = fy + h00;
                b0 = b1 = fy + bottom;
            } else if (isLiqNeighbor(x - 1, y, z)) {
                t0 = t1 = fy + 1.f;
                b0 = fy + h01; b1 = fy + h00;
            } else {
                t0 = t1 = fy + 1.f;
                b0 = b1 = fy + bottom;
            }
            float ua,va,ub,vb,uc,vc,ud,vd;
            sideUV(t0 - fy, t1 - fy, ua,va, ub,vb, uc,vc, ud,vd);
            set(0, fx, b1, fz,   uc, vc); set(1, fx, t1, fz,   ub, vb);
            set(2, fx, t0, fz+1, ua, va); set(3, fx, b0, fz+1, ud, vd);
            push(); break;
        }
        case 2: { // YP
            set(0, fx,   fy+h00, fz,   fu[0], fv[0]);
            set(1, fx,   fy+h01, fz+1, fu[1], fv[1]);
            set(2, fx+1, fy+h11, fz+1, fu[2], fv[2]);
            set(3, fx+1, fy+h10, fz,   fu[3], fv[3]);
            push();
            int lt = CellLiquidType(grid, x, y, z);
            if (lt == 0) {
                set(0, fx+1, fy+h10, fz,   fu[3], fv[3]);
                set(1, fx+1, fy+h11, fz+1, fu[2], fv[2]);
                set(2, fx,   fy+h01, fz+1, fu[1], fv[1]);
                set(3, fx,   fy+h00, fz,   fu[0], fv[0]);
                push();
            }
            break;
        }
        case 3: { // YN
            float b = fy + bottom;
            set(0, fx,   b, fz,   0.f, 0.f); set(1, fx,   b, fz+1, 0.f, 1.f);
            set(2, fx+1, b, fz+1, 1.f, 1.f); set(3, fx+1, b, fz,   1.f, 0.f);
            push(); break;
        }
        case 4: { // ZP
            float t0, t1, b0, b1;
            if (!covered) {
                t0 = fy + h01; t1 = fy + h11;
                b0 = b1 = fy + bottom;
            } else if (isLiqNeighbor(x, y, z + 1)) {
                t0 = t1 = fy + 1.f;
                b0 = fy + h01; b1 = fy + h11;
            } else {
                t0 = t1 = fy + 1.f;
                b0 = b1 = fy + bottom;
            }
            float ua,va,ub,vb,uc,vc,ud,vd;
            sideUV(t0 - fy, t1 - fy, ua,va, ub,vb, uc,vc, ud,vd);
            set(0, fx+1, b1, fz+1, uc, vc); set(1, fx+1, t1, fz+1, ub, vb);
            set(2, fx,   t0, fz+1, ua, va); set(3, fx,   b0, fz+1, ud, vd);
            push(); break;
        }
        case 5: { // ZN
            float t0, t1, b0, b1;
            if (!covered) {
                t0 = fy + h00; t1 = fy + h10;
                b0 = b1 = fy + bottom;
            } else if (isLiqNeighbor(x, y, z - 1)) {
                t0 = t1 = fy + 1.f;
                b0 = fy + h00; b1 = fy + h10;
            } else {
                t0 = t1 = fy + 1.f;
                b0 = b1 = fy + bottom;
            }
            float ua,va,ub,vb,uc,vc,ud,vd;
            sideUV(t0 - fy, t1 - fy, ua,va, ub,vb, uc,vc, ud,vd);
            set(0, fx,   b0, fz, ud, vd); set(1, fx,   t0, fz, ua, va);
            set(2, fx+1, t1, fz, ub, vb); set(3, fx+1, b1, fz, uc, vc);
            push(); break;
        }
        default: break;
    }
}


void RegionMesher::Build(GridData& grid, int ox, int oy, int oz,
                         const std::vector<BlockDef>& defs, MeshBuffer layers[7],
                         const LightMap* lights) {
    // Binary: MeshBuffer 7 layers; PushQuads(this, MBI, ...) → layer[MBI].
    // LeavesQuality (grid+0xec)==0 forces leaves types to layer 0.
    // Does NOT change NeedFace / AddBlockFace / BH geometry — only destination buffer.
    for (int i = 0; i < 7; ++i) layers[i].Clear();
    const int S = 16;
    (void)defs;
    const int leavesQ = (int)grid.GetLeavesQuality(); // GridData+0xec

    for (int z = 0; z < S; ++z)
    for (int y = 0; y < S; ++y)
    for (int x = 0; x < S; ++x) {
        int wx = ox + x, wy = oy + y, wz = oz + z;
        int cidx = grid.CoordToIndex(wx, wy, wz);
        if (cidx < 0) continue;
        unsigned char t = grid.cellTypes[cidx];
        unsigned short st = (cidx < (int)grid.cellStates.size()) ? grid.cellStates[cidx] : 0;
        const int liquidType = CellLiquidType(grid, wx, wy, wz);
        // Pure air with no fluid → skip. Waterlogged solids (t≠0 + fluid) still mesh.
        if (t == 0 && liquidType < 0) continue;

        // 1) Solid / model geometry (including waterlogged hosts).
        // Old path: liquidType>=0 → water faces only + continue → host invisible.
        if (t != 0) {
            const Material* mat = grid.GetMaterial((int)t);
            if (mat) {
                int mbi = (int)mat->prop02();
                if (mbi < 0) mbi = 0;
                if (mbi > 6) mbi = 6;
                if (leavesQ == (int)GridData::LeavesQuality::Off &&
                    (t == 10 || t == 0x14 || t == 0x55 || t == 20 || t == 85))
                    mbi = 0;
                MeshBuffer& dst = layers[mbi];
                uint8_t cls = mat->prop01();
                if (cls == 1 || cls == 4) {
                    AddCross(dst, wx, wy, wz, *mat, lights);
                } else if (cls == 2) {
                    AddTorch(dst, grid, wx, wy, wz, *mat, lights);
                } else if (cls == 3) {
                    AddLadder(dst, grid, wx, wy, wz, *mat, lights);
                } else if (cls == 5 || cls == 6 || cls == 7 || cls == 8 || cls == 9 || cls == 10) {
                    AddBlockFace(dst, grid, wx, wy, wz, *mat, /*ourFace=*/0, /*nf=*/1, lights);
                } else {
                    for (int face = 0; face < 6; ++face) {
                        int nf = NeedFace(grid, wx, wy, wz, face);
                        if (nf == 0) continue;
                        AddBlockFace(dst, grid, wx, wy, wz, *mat, face, nf, lights);
                    }
                }
            }
        }

        // 2) Liquid surface (pure fluid cell OR waterlogged host).
        // kiloblocks AddWaterFace pass rules (water 3 still / 4 flow; lava 5/6):
        //   default pass = flow (4/6)
        //   top (YP): flowDir < 0 → still (3/5), else flow + kFlowUV[dir]
        //   bottom (YN): always still (3/5)
        //   sides: stay on flow pass — even for "still" sources (binary mixture)
        if (liquidType >= 0) {
            int flowDir = grid.GetWaterFlowDirection(wx, wy, wz);
            const int stillL = (liquidType == 0) ? 3 : 5;
            const int flowL  = (liquidType == 0) ? 4 : 6;
            float h = WaterHeightFrac(grid, wx, wy, wz);
            if (h > 0.f) {
                for (int face = 0; face < 6; ++face) {
                    if (WaterNeedFace(grid, wx, wy, wz, face) == 0) continue;
                    int layer = flowL;
                    if (face == 2) { // our YP
                        if (flowDir < 0) layer = stillL;
                    } else if (face == 3) { // our YN
                        layer = stillL;
                    }
                    MeshBuffer& wdst = layers[layer];
                    float u0 = 0.f, v0 = 0.f, u1 = 1.f, v1 = 1.f;
                    uint32_t col = (liquidType == 0) ? 0xA0FFFFFF : 0xE0FF6030;
                    if (lights) {
                        // Binary AddWaterFace: prefer GetLightInside(cell), then
                        // outside if brighter and light flows through the face.
                        // Using GetFaceLight alone samples the *neighbour* with a
                        // solid face-mode → interior water sides looked striped /
                        // over-dark. Sample self first; take max with outside.
                        uint16_t inside = lights->GetLight(wx, wy, wz);
                        int ox = wx, oy = wy, oz = wz;
                        switch (face) {
                            case 0: ox++; break; case 1: ox--; break;
                            case 2: oy++; break; case 3: oy--; break;
                            case 4: oz++; break; case 5: oz--; break;
                        }
                        uint16_t outside = lights->GetLight(ox, oy, oz);
                        uint16_t pick = inside;
                        if ((outside & 0xFF) > (inside & 0xFF))
                            pick = outside;
                        // Mild face mode (binary packs mode on the sample).
                        uint16_t mode = lights->GetFaceLight(wx, wy, wz, face) & 0x3800;
                        uint32_t lc = lights->GetLightColor((uint16_t)((pick & ~0x3800) | mode));
                        col = (lc & 0x00FFFFFFu) | ((liquidType == 0) ? 0xA0000000u : 0xE0000000u);
                    }
                    EmitWaterFace(grid, wdst, wx, wy, wz, face, u0, v0, u1, v1, col);
                }
            }
        }
        (void)st;
    }
}

// DrawPrimitive @ 0xcfa30 — GLES client arrays, PCT1Vertex stride 24
#if defined(__ANDROID__)
#include <GLES/gl.h>
void DrawPrimitive(unsigned int mode, const PCT1Vertex* verts, const uint16_t* indices,
                   int indexCount, int) {
    // Binary DrawPrimitive @ 0xcfa30: client arrays only. Texture enable/bind is
    // owned by RenderState / caller (Screen::ApplyState) — do NOT force GL_TEXTURE_2D
    // here or untextured sky/stars sample an incomplete unit and go black.
    if (!verts || !indices || indexCount <= 0) return;
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glEnableClientState(GL_TEXTURE_COORD_ARRAY);
    const char* base = reinterpret_cast<const char*>(verts);
    glVertexPointer(3, GL_FLOAT, 24, base + 0);
    glColorPointer(4, GL_UNSIGNED_BYTE, 24, base + 12);
    glTexCoordPointer(2, GL_FLOAT, 24, base + 16);
    glDrawElements(mode, indexCount, GL_UNSIGNED_SHORT, indices);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
}
#else
void DrawPrimitive(unsigned int, const PCT1Vertex*, const uint16_t*, int, int) {}
#endif

// DrawCursor @ 0x59a70
// GetCellSelectionBox → expand by eps=0.01 → line-list AABB → DrawPrimitive(GL_LINES).
// face 0..5 reserved for binary face-emphasis jumptable (optional); full box always drawn.
void DrawCursor(GridData& grid, int cellIndex, int /*unusedHitFlags*/, int /*face*/, uint32_t color) {
    if (cellIndex < 0) return;
    Vector mn, mx;
    grid.GetCellSelectionBox(cellIndex, mn, mx);
    const float eps = 0.01f; // binary float @ 0x107e30
    mn.x -= eps; mn.y -= eps; mn.z -= eps;
    mx.x += eps; mx.y += eps; mx.z += eps;

    // 8 corners
    PCT1Vertex v[8];
    auto set = [&](int i, float x, float y, float z) {
        v[i].x = x; v[i].y = y; v[i].z = z;
        v[i].color = color;
        v[i].u = 0.f; v[i].v = 0.f;
    };
    set(0, mn.x, mn.y, mn.z);
    set(1, mx.x, mn.y, mn.z);
    set(2, mx.x, mx.y, mn.z);
    set(3, mn.x, mx.y, mn.z);
    set(4, mn.x, mn.y, mx.z);
    set(5, mx.x, mn.y, mx.z);
    set(6, mx.x, mx.y, mx.z);
    set(7, mn.x, mx.y, mx.z);

    // 12 edges as line list (binary AddBBox topology)
    static const uint16_t idx[24] = {
        0,1, 1,2, 2,3, 3,0, // bottom
        4,5, 5,6, 6,7, 7,4, // top
        0,4, 1,5, 2,6, 3,7  // verticals
    };
#if defined(__ANDROID__)
#ifndef GL_LINES
#define GL_LINES 0x0001
#endif
    // Binary: disable texture for untextured cursor lines (RenderState path)
    glDisable(GL_TEXTURE_2D);
    DrawPrimitive(GL_LINES, v, idx, 24, 0);
    glEnable(GL_TEXTURE_2D);
#else
    (void)v; (void)idx;
#endif
}

// Open-side indicator on the hit face of the existing cursor frame.
//
// openDir must be the *tangent* swing direction (perpendicular to the closed
// panel), NOT (openNormal - closedNormal). The difference of face normals is a
// diagonal (±X and ±Z); when the player faces along X the strip then sits on the
// near/far edge of the hit face (toward/away from the player) instead of left/right.
// Table: closed X-face → open is always a Z-face (±Z); closed Z-face → open ±X.
void DrawDoorHingeIndicator(GridData& grid, int cellIndex, int face, unsigned short doorState,
                            uint32_t color) {
    if (cellIndex < 0 || face < 0 || face > 5) return;

    static const int kDoorFaceBin[16] = {2, 3, 5, 0, 2, 3, 5, 0, 3, 5, 0, 2, 0, 2, 3, 5};
    const int cfg = doorState & 0xf;
    const int closedBin = kDoorFaceBin[cfg];
    const int openBin = kDoorFaceBin[(cfg | 8) & 0xf];

    // Pure horizontal swing tangent (left/right along the wall).
    float odx = 0.f, odz = 0.f;
    if (closedBin == 0 || closedBin == 3) {
        // Panel on ±X → opens onto a Z face
        odz = (openBin == 2) ? 1.f : (openBin == 5) ? -1.f : 0.f;
    } else if (closedBin == 2 || closedBin == 5) {
        // Panel on ±Z → opens onto an X face
        odx = (openBin == 0) ? 1.f : (openBin == 3) ? -1.f : 0.f;
    }
    if (odx == 0.f && odz == 0.f) return;

    Vector mn, mx;
    grid.GetCellSelectionBox(cellIndex, mn, mx);
    // Same eps as DrawCursor — strip on the wire, no extra outward bias.
    const float eps = 0.01f;
    mn.x -= eps; mn.y -= eps; mn.z -= eps;
    mx.x += eps; mx.y += eps; mx.z += eps;

    const float midx = 0.5f * (mn.x + mx.x);
    const float midy = 0.5f * (mn.y + mx.y);
    const float midz = 0.5f * (mn.z + mx.z);

    // Candidate edge midpoints on the hit face (vertical edges for side faces;
    // horizontal X/Z edges for top/bottom). Score by dot with openDir.
    struct Edge { float x, y, z; };
    Edge edges[4];
    int nEdges = 0;
    float fx = midx, fy = midy, fz = midz;

    switch (face) {
        case 0: // XP: vertical edges at ±Z
            fx = mx.x; fy = midy; fz = midz;
            edges[0] = {mx.x, midy, mn.z};
            edges[1] = {mx.x, midy, mx.z};
            nEdges = 2;
            break;
        case 3: // XN
            fx = mn.x; fy = midy; fz = midz;
            edges[0] = {mn.x, midy, mn.z};
            edges[1] = {mn.x, midy, mx.z};
            nEdges = 2;
            break;
        case 2: // ZP: vertical edges at ±X
            fx = midx; fy = midy; fz = mx.z;
            edges[0] = {mn.x, midy, mx.z};
            edges[1] = {mx.x, midy, mx.z};
            nEdges = 2;
            break;
        case 5: // ZN
            fx = midx; fy = midy; fz = mn.z;
            edges[0] = {mn.x, midy, mn.z};
            edges[1] = {mx.x, midy, mn.z};
            nEdges = 2;
            break;
        case 1: // YP: four horizontal outline mid-edges
            fx = midx; fy = mx.y; fz = midz;
            edges[0] = {mn.x, mx.y, midz};
            edges[1] = {mx.x, mx.y, midz};
            edges[2] = {midx, mx.y, mn.z};
            edges[3] = {midx, mx.y, mx.z};
            nEdges = 4;
            break;
        default: // YN
            fx = midx; fy = mn.y; fz = midz;
            edges[0] = {mn.x, mn.y, midz};
            edges[1] = {mx.x, mn.y, midz};
            edges[2] = {midx, mn.y, mn.z};
            edges[3] = {midx, mn.y, mx.z};
            nEdges = 4;
            break;
    }

    int best = 0;
    float bestScore = -1e30f;
    for (int i = 0; i < nEdges; ++i) {
        float sx = edges[i].x - fx;
        float sy = edges[i].y - fy;
        float sz = edges[i].z - fz;
        // openDir is XZ-only; ignore sy
        float score = sx * odx + sz * odz;
        if (score > bestScore) {
            bestScore = score;
            best = i;
        }
    }
    // Degenerate: openDir lies along face normal (should not happen with pure tangent).
    if (bestScore < 1e-6f && bestScore > -1e-6f) return;

    float ex = edges[best].x, ey = edges[best].y, ez = edges[best].z;
    float dx = fx - ex, dy = fy - ey, dz = fz - ez;
    float len = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (len < 1e-5f) return;
    dx /= len; dy /= len; dz /= len;

    const float stripLen = 0.16f;
    float ix = ex + dx * stripLen;
    float iy = ey + dy * stripLen;
    float iz = ez + dz * stripLen;

    PCT1Vertex v[2];
    auto set = [&](int i, float x, float y, float z) {
        v[i].x = x; v[i].y = y; v[i].z = z;
        v[i].color = color;
        v[i].u = 0.f; v[i].v = 0.f;
    };
    set(0, ex, ey, ez);
    set(1, ix, iy, iz);
    static const uint16_t idx[2] = {0, 1};
#if defined(__ANDROID__)
#ifndef GL_LINES
#define GL_LINES 0x0001
#endif
    glDisable(GL_TEXTURE_2D);
    DrawPrimitive(GL_LINES, v, idx, 2, 0);
    glEnable(GL_TEXTURE_2D);
#else
    (void)v; (void)idx;
#endif
}

