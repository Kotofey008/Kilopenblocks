#include "Mesh.h"
#include "Texture.h"
#include "TreeBuilder.h"
#include <algorithm>
#include <cstring>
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

    // Stairs (BMT 6): facing = state&3, upper = state&4
    // Binary-ish: back face of stair gets full slab; step faces partial.
    if (selfBmt == 6) {
        int dir = selfSt & 3; // 0=+Z 1=-Z 2=+X 3=-X  (project convention used in ConfigureState)
        bool upper = selfUpside;
        // Map dir to "high" ourFace: 0→+Z(4), 1→-Z(5), 2→+X(0), 3→-X(1)
        static const int kHighFace[4] = { 4, 5, 0, 1 };
        int highFace = kHighFace[dir];
        if (nIdx < 0) {
            if (face == 2) return upper ? 1 : 2; // +Y
            if (face == 3) return upper ? 2 : 1; // -Y
            return 2;
        }
        unsigned char nType = grid.cellTypes[nIdx];
        const Material* nMat = grid.GetMaterial((int)nType);
        unsigned short nSt = (nIdx < (int)grid.cellStates.size()) ? grid.cellStates[nIdx] : 0;
        uint8_t nBmt = nMat ? nMat->prop01() : 0;
        if (nType == 0) return 2;
        if (nBmt == 6) {
            // Same orientation+upper → cull shared face; else emit
            if ((nSt & 7) == (selfSt & 7)) return 0;
            return 2;
        }
        if (nBmt == 7) return 2;
        if (nBmt != 0) return 2;
        uint8_t nHt = nMat ? nMat->height() : 0x10;
        if (nHt > 0x0f) {
            // Full solid neighbour: hide faces fully covered
            if (face == 2 && !upper) return 0;
            if (face == 3 && upper) return 0;
            if (face != highFace && face != 2 && face != 3) {
                // side against full solid — still need step silhouette on high side
                return (face == highFace) ? 2 : 0;
            }
            return (face == highFace) ? 2 : 0;
        }
        return 2;
    }

    // ========== BMT 0 solid / slab ==========
    if (selfBmt != 0)
        return 1; // safety for any stray class

    if (nIdx < 0) {
        // World edge
        if (face == 2) { // +Y
            if (selfHt > 0x0f) return selfAll ? 2 : 2;
            return selfUpside ? 2 : 1;
        }
        if (face == 3) { // -Y
            if (selfHt > 0x0f) return 2;
            return selfUpside ? 1 : 2;
        }
        // Horizontal edge: partial if slab else full
        return (selfHt < 0x10) ? 2 : (selfAll ? 2 : 1);
    }

    unsigned char nType = grid.cellTypes[nIdx];
    const Material* nMat = grid.GetMaterial((int)nType);
    unsigned short nSt = (nIdx < (int)grid.cellStates.size()) ? grid.cellStates[nIdx] : 0;
    uint8_t nBmt = nMat ? nMat->prop01() : 0;
    uint8_t nHt = nMat ? nMat->height() : 0x10;
    bool nUpside = (nSt & 4) != 0;

    // Same type leaves-style inner cull when LeavesQuality==Off and All faces
    if (nType == selfType && selfType != 0) {
        if (grid.GetLeavesQuality() == GridData::LeavesQuality::Off &&
            (selfType == 10 || selfType == 0x14 || selfType == 0x55)) {
            // Fast leaves: cull internal faces
            if (!selfAll) return 0;
        }
    }

    if (nType == 0)
        return (selfHt < 0x10) ? 2 : (selfAll ? 2 : 1);

    // Neighbour non-solid mesh class → always show (with partial flag)
    if (nBmt != 0) {
        if (nBmt == 6) {
            // Against stairs: if stair faces away and covers full height mid
            int nDir = nSt & 3;
            static const int kHighFace[4] = { 4, 5, 0, 1 };
            int nHigh = kHighFace[nDir];
            // If looking into the solid back of the stair and heights cover → cull
            if (face != nHigh && nHt > 8 && selfHt <= 8)
                return 0;
            return 2;
        }
        if (nBmt == 7) return 2;
        return 2;
    }

    // Both BMT 0 — height + upside comparison (binary 0x835eb..)
    if (nHt > 0x0f) {
        // Full neighbour covers this face for equal/full self
        if (selfHt > 0x0f) return selfAll ? 2 : 0;
        // Self slab against full block
        if (face == 2) return selfUpside ? 2 : 0; // top of bottom-slab covered
        if (face == 3) return selfUpside ? 0 : 2;
        // Side: show if slab thinner or opposite upside
        if (selfHt < 0x10) {
            if (((selfSt ^ nSt) & 4) == 0) return 0;
            return 2;
        }
        return 0;
    }
    if (nHt < selfHt)
        return 2;
    if (nHt == selfHt) {
        if (((selfSt ^ nSt) & 4) == 0) return selfAll ? 2 : 0;
        return 2;
    }
    // Neighbour shorter
    return 2;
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
float RegionMesher::WaterHeightFrac(GridData& grid, int x, int y, int z) {
    // Delegate to GetWaterBlockHeight (units 0..0x80); 0x80 → full cell
    int units = grid.GetWaterBlockHeight(x, y, z, 0, 0);
    if (units <= 0) return 0.f;
    if (units >= 0x80) return 1.f;
    return (float)units / 16.f;
}

// Corner height for seamless liquid surface (GetWaterBlockFaceYP samples
// GetWaterBlockHeight at neighbour offsets). Corner (cx,cz) ∈ {0,1}² is the
// max height among the up-to-4 water cells that touch that vertical edge.
static float WaterCornerHeight(GridData& grid, int x, int y, int z, int cx, int cz) {
    // Match liquid type of centre cell (water corners only with water, lava with lava)
    int lt = RegionMesher::CellLiquidType(grid, x, y, z);
    float best = 0.f;
    bool any = false;
    for (int ox = x + cx - 1; ox <= x + cx; ++ox) {
        for (int oz = z + cz - 1; oz <= z + cz; ++oz) {
            if (RegionMesher::CellLiquidType(grid, ox, y, oz) != lt) continue;
            float h = RegionMesher::WaterHeightFrac(grid, ox, y, oz);
            if (!any || h > best) { best = h; any = true; }
        }
    }
    if (!any)
        return RegionMesher::WaterHeightFrac(grid, x, y, z);
    return best;
}

// WaterNeedFace* family @ 0x855c0–0x867f0
// Core rule (YN/YP recovered): if neighbour is also water and flow allowed both
// ways → cull (return 0). Otherwise emit against air / solid / empty.
int RegionMesher::WaterNeedFace(GridData& grid, int x, int y, int z, int face) {
    // WaterNeedFace* family: LiquidType-aware cull with mutual IsFlowAllowed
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
    if (ni < 0) return 1;
    int nlt = CellLiquidType(grid, nx, ny, nz);
    if (nlt == lt) {
        // Binary WaterNeedFace*: cull only when mutual IsFlowAllowed both ways
        if (self >= 0 &&
            grid.IsFlowAllowed(self, outF) &&
            grid.IsFlowAllowed(ni, inF))
            return 0;
        // Same liquid but flow blocked in a direction → still no internal face
        // when both cells are full liquid columns (height continuity is meshed
        // via corner heights on YP, not side faces between equal liquids).
        return 0;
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
static int UvrTableFacing(int stateFacing, uint8_t uvr) {
    int f = stateFacing & 3;
    // UVR bit2 (value 4): binary remaps facing 1→3, 2→0 before table index
    if (uvr & 4) {
        if (f == 1) f = 3;
        else if (f == 2) f = 0;
    }
    return (f + 2) & 3;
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
            // UVR bit1 (value 2, set in UVR=3): after table, ZP/ZN material indices
            // are opposite the player-facing convention used for UVR=1 sides.
            // Binary table @ 0x10a1a0 maps world face→mat face; with (state+2)&3
            // X sides match, but ZP(2)/ZN(5) read inverted for bit1 blocks (bed).
            // Swap mat ZP↔ZN when bit1 set so near face gets the intended front tile.
            if ((uvr & 2) != 0) {
                if (matBin == 2) matBin = 5;
                else if (matBin == 5) matBin = 2;
            }
        }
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

// AddCross @ 0x8d750 — two crossed quads.
// BMT 1: diagonal cross (plants). BMT 4: axis-aligned cane/crop planes.
// UV from mat Uzp/Vzp (+0x0e/+0x14). XT/YT/ZT signed 1/16 offsets. No subU/subV.
void RegionMesher::AddCross(MeshBuffer& out, int x, int y, int z,
                            const Material& mat, const LightMap* lights) {
    float u0, v0, u1, v1;
    Texture::TileUV((int)mat.raw[0x0e], (int)mat.raw[0x14], u0, v0, u1, v1);
    float ox = (float)x + (int8_t)mat.raw[0x09] / 16.f;
    float oy = (float)y + (int8_t)mat.raw[0x0a] / 16.f;
    float oz = (float)z + (int8_t)mat.raw[0x0b] / 16.f;
    uint32_t col = FaceColor(lights, x, y, z, 2); // use +Y light
    // Height from H field (1/16); default full cell
    float h = (float)mat.sizeH();
    if (h <= 0.f) h = 16.f;
    if (h > 16.f) h = 16.f;
    float y0 = oy;
    float y1 = oy + h / 16.f;

    auto pushTwoSided = [&](float x0, float y0_, float z0, float x1, float y1_, float z1,
                            float x2, float y2, float z2, float x3, float y3, float z3) {
        PCT1Vertex v[4];
        auto set = [&](int i, float px, float py, float pz, float uu, float vv) {
            v[i].x = px; v[i].y = py; v[i].z = pz;
            v[i].color = col; v[i].u = uu; v[i].v = vv;
        };
        set(0, x0, y0_, z0, u0, v1); set(1, x1, y1_, z1, u0, v0);
        set(2, x2, y2, z2, u1, v0); set(3, x3, y3, z3, u1, v1);
        out.PushQuad(v);
        set(0, x3, y3, z3, u1, v1); set(1, x2, y2, z2, u1, v0);
        set(2, x1, y1_, z1, u0, v0); set(3, x0, y0_, z0, u0, v1);
        out.PushQuad(v);
    };

    const uint8_t cls = mat.prop01();
    if (cls == 4) {
        // Cane: axis-aligned planes through cell center (binary kCanePos style)
        // Plane on X (vary Z), plane on Z (vary X) — full width
        pushTwoSided(ox + 1.f, y1, oz + 1.f,  ox, y1, oz,
                     ox, y0, oz,  ox + 1.f, y0, oz + 1.f);
        pushTwoSided(ox + 1.f, y1, oz,  ox, y1, oz + 1.f,
                     ox, y0, oz + 1.f,  ox + 1.f, y0, oz);
    } else {
        // Cross: diagonals (binary kCrossPos — inset to center ±)
        // Diagonal 1: (1,y,0.5) → (0,y,0.5) wait — classic X plant:
        // corners (1,1,0.5)-(0,1,0.5)-(0,0,0.5)-(1,0,0.5) is not diagonal.
        // True diagonals:
        pushTwoSided(ox + 1.f, y1, oz + 1.f,  ox, y1, oz,
                     ox, y0, oz,  ox + 1.f, y0, oz + 1.f);
        pushTwoSided(ox, y1, oz + 1.f,  ox + 1.f, y1, oz,
                     ox + 1.f, y0, oz,  ox, y0, oz + 1.f);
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

// AddLadder @ 0x8dc50 — thin plane against support face (state&7 binary face).
// Light sampled toward open side of the cell.
void RegionMesher::AddLadder(MeshBuffer& out, GridData& grid, int x, int y, int z,
                             const Material& mat, const LightMap* lights) {
    int idx = grid.CoordToIndex(x, y, z);
    unsigned short st = (idx >= 0 && idx < (int)grid.cellStates.size()) ? grid.cellStates[idx] : 0;
    int binFace = st & 7; // 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN
    float u0, v0, u1, v1;
    FaceUV(mat, BinToOurFace(binFace <= 5 ? binFace : 0), u0, v0, u1, v1, st);
    float fx = (float)x, fy = (float)y, fz = (float)z;
    const float th = 3.f / 16.f; // ladder thickness toward cell interior

    // Light from open side (opposite attach)
    int lightOur = 0;
    switch (binFace) {
        case 0: lightOur = 1; break; // attached +X wall → light from -X
        case 3: lightOur = 0; break;
        case 2: lightOur = 5; break;
        case 5: lightOur = 4; break;
        case 1: lightOur = 3; break;
        case 4: lightOur = 2; break;
        default: lightOur = 0; break;
    }
    uint32_t col = FaceColor(lights, x, y, z, lightOur);

    // Two-sided thin quad
    auto pushPlane = [&](float x0, float y0, float z0, float x1, float y1, float z1,
                         float x2, float y2, float z2, float x3, float y3, float z3) {
        PCT1Vertex v[4];
        auto set = [&](int i, float px, float py, float pz, float uu, float vv) {
            v[i].x = px; v[i].y = py; v[i].z = pz;
            v[i].color = col; v[i].u = uu; v[i].v = vv;
        };
        set(0, x0, y0, z0, u0, v1); set(1, x1, y1, z1, u0, v0);
        set(2, x2, y2, z2, u1, v0); set(3, x3, y3, z3, u1, v1);
        out.PushQuad(v);
        set(0, x3, y3, z3, u1, v1); set(1, x2, y2, z2, u1, v0);
        set(2, x1, y1, z1, u0, v0); set(3, x0, y0, z0, u0, v1);
        out.PushQuad(v);
    };

    switch (binFace) {
        case 0: // XP support → plane near x+1
            pushPlane(fx + 1.f - th, fy + 1.f, fz,  fx + 1.f - th, fy + 1.f, fz + 1.f,
                      fx + 1.f - th, fy, fz + 1.f,  fx + 1.f - th, fy, fz);
            break;
        case 3: // XN support → plane near x
            pushPlane(fx + th, fy + 1.f, fz + 1.f,  fx + th, fy + 1.f, fz,
                      fx + th, fy, fz,  fx + th, fy, fz + 1.f);
            break;
        case 2: // ZP support → plane near z+1
            pushPlane(fx + 1.f, fy + 1.f, fz + 1.f - th,  fx, fy + 1.f, fz + 1.f - th,
                      fx, fy, fz + 1.f - th,  fx + 1.f, fy, fz + 1.f - th);
            break;
        case 5: // ZN support → plane near z
            pushPlane(fx, fy + 1.f, fz + th,  fx + 1.f, fy + 1.f, fz + th,
                      fx + 1.f, fy, fz + th,  fx, fy, fz + th);
            break;
        case 1: // YP (rare) — floor-ceiling style
            pushPlane(fx, fy + 1.f - th, fz,  fx, fy + 1.f - th, fz + 1.f,
                      fx + 1.f, fy + 1.f - th, fz + 1.f,  fx + 1.f, fy + 1.f - th, fz);
            break;
        case 4: // YN
            pushPlane(fx, fy + th, fz + 1.f,  fx, fy + th, fz,
                      fx + 1.f, fy + th, fz,  fx + 1.f, fy + th, fz + 1.f);
            break;
        default:
            pushPlane(fx + th, fy + 1.f, fz,  fx + th, fy + 1.f, fz + 1.f,
                      fx + th, fy, fz + 1.f,  fx + th, fy, fz);
            break;
    }
}

// AddBlockFace @ 0x877a0 — full geometry for BMT 0,5,6,7,8,9,10.
// No subU/subV. Torch (BMT 2) handled by AddTorch. Units: world floats.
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
    float u0, v0, u1, v1;
    FaceUV(mat, ourFace, u0, v0, u1, v1, st);
    uint32_t col = FaceColor(lights, x, y, z, ourFace);
    float fx = (float)x, fy = (float)y, fz = (float)z;
    int uvRot = 0;
    if ((mat.uvr() & 2) != 0 && (ourFace == 2 || ourFace == 3))
        uvRot = UvrTableFacing((int)st & 3, mat.uvr()) | 4;

    auto emitBoxFace = [&](float x0, float y0, float z0, float x1, float y1, float z1,
                           int face, uint32_t c) {
        EmitAxisFace(out, x0, y0, z0, x1, y1, z1, face, u0, v0, u1, v1, c, uvRot);
    };

    // ---- BMT 0: solid / slab ----
    if (cls == 0) {
        int ht = (int)mat.height();
        if (ht <= 0 || ht > 16) ht = 16;
        const bool upside = (st & 4) != 0;
        if (ht >= 0x10) {
            EmitFace(out, x, y, z, ourFace, u0, v0, u1, v1, col, uvRot);
            return;
        }
        float y0 = fy;
        float y1 = fy + (float)ht / 16.f;
        if (upside) {
            y1 = fy + 1.f;
            y0 = y1 - (float)ht / 16.f;
        }
        float su0 = u0, sv0 = v0, su1 = u1, sv1 = v1;
        if (ourFace == 0 || ourFace == 1 || ourFace == 4 || ourFace == 5) {
            const float frac = (float)ht / 16.f;
            if (!upside) sv0 = v1 + (v0 - v1) * frac;
            else sv1 = v0 + (v1 - v0) * frac;
        }
        EmitAxisFace(out, fx, y0, fz, fx + 1.f, y1, fz + 1.f,
                     ourFace, su0, sv0, su1, sv1, col, uvRot);
        return;
    }

    // ---- BMT 5: fence — post 6..10/16 + dual rails to connectable neighbours ----
    if (cls == 5) {
        const float p0 = 6.f / 16.f, p1 = 10.f / 16.f;
        const float railY[2][2] = {{6.f / 16.f, 9.f / 16.f}, {12.f / 16.f, 15.f / 16.f}};
        auto neighConnect = [&](int nx, int ny, int nz) -> bool {
            int ni = grid.CoordToIndex(nx, ny, nz);
            if (ni < 0) return false;
            unsigned char nt = grid.cellTypes[ni];
            if (nt == 0) return false;
            // Live neighbour rule + state connection bits (st bits used by some gens)
            if (CanFenceConnect(grid.GetMaterial((int)nt))) return true;
            return false;
        };
        // Post: emit on every face pass (thin box sides)
        if (ourFace == 0)
            emitBoxFace(fx + p1, fy, fz + p0, fx + p1, fy + 1.f, fz + p1, ourFace, col);
        else if (ourFace == 1)
            emitBoxFace(fx + p0, fy, fz + p0, fx + p0, fy + 1.f, fz + p1, ourFace, col);
        else if (ourFace == 4)
            emitBoxFace(fx + p0, fy, fz + p1, fx + p1, fy + 1.f, fz + p1, ourFace, col);
        else if (ourFace == 5)
            emitBoxFace(fx + p0, fy, fz + p0, fx + p1, fy + 1.f, fz + p0, ourFace, col);
        else if (ourFace == 2)
            emitBoxFace(fx + p0, fy + 1.f, fz + p0, fx + p1, fy + 1.f, fz + p1, ourFace, col);
        else if (ourFace == 3)
            emitBoxFace(fx + p0, fy, fz + p0, fx + p1, fy, fz + p1, ourFace, col);

        auto emitRail = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
            for (int f = 0; f < 6; ++f)
                EmitAxisFace(out, x0, y0, z0, x1, y1, z1, f, u0, v0, u1, v1, col, 0);
        };
        // Rails owned by +X / +Z passes only
        if (ourFace == 0) {
            if (neighConnect(x + 1, y, z) || (st & 1)) {
                for (int r = 0; r < 2; ++r)
                    emitRail(fx + p1, fy + railY[r][0], fz + p0,
                             fx + 1.f, fy + railY[r][1], fz + p1);
            }
            if (neighConnect(x - 1, y, z) || (st & 4)) {
                for (int r = 0; r < 2; ++r)
                    emitRail(fx, fy + railY[r][0], fz + p0,
                             fx + p0, fy + railY[r][1], fz + p1);
            }
        } else if (ourFace == 4) {
            if (neighConnect(x, y, z + 1) || (st & 2)) {
                for (int r = 0; r < 2; ++r)
                    emitRail(fx + p0, fy + railY[r][0], fz + p1,
                             fx + p1, fy + railY[r][1], fz + 1.f);
            }
            if (neighConnect(x, y, z - 1) || (st & 8)) {
                for (int r = 0; r < 2; ++r)
                    emitRail(fx + p0, fy + railY[r][0], fz,
                             fx + p1, fy + railY[r][1], fz + p0);
            }
        }
        return;
    }

    // ---- BMT 6: stairs — two half-slabs, dir=state&3, upper=state&4 ----
    if (cls == 6) {
        int facing = st & 3;
        bool upside = (st & 4) != 0;
        float yLow0 = upside ? fy + 0.5f : fy;
        float yLow1 = yLow0 + 0.5f;
        float yHigh0 = upside ? fy : fy + 0.5f;
        float yHigh1 = yHigh0 + 0.5f;
        // High step occupies +Z/+X half depending on facing
        // facing 0=+Z high, 1=-Z high, 2=+X high, 3=-X high
        auto emitSlab = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
            EmitAxisFace(out, x0, y0, z0, x1, y1, z1, ourFace, u0, v0, u1, v1, col, uvRot);
        };
        if (ourFace == 2 || ourFace == 3) {
            // Top/bottom: always emit both step tops as separate rects on Y faces
            if (ourFace == 2) {
                // low step top
                if (!upside)
                    emitSlab(fx, yLow1, fz, fx + 1.f, yLow1, fz + 1.f);
                else
                    emitSlab(fx, yHigh1, fz, fx + 1.f, yHigh1, fz + 1.f);
                // high step top region only on the high half
                if (facing == 0) emitSlab(fx, yHigh1, fz + 0.5f, fx + 1.f, yHigh1, fz + 1.f);
                else if (facing == 1) emitSlab(fx, yHigh1, fz, fx + 1.f, yHigh1, fz + 0.5f);
                else if (facing == 2) emitSlab(fx + 0.5f, yHigh1, fz, fx + 1.f, yHigh1, fz + 1.f);
                else emitSlab(fx, yHigh1, fz, fx + 0.5f, yHigh1, fz + 1.f);
            } else {
                // bottom face
                emitSlab(fx, yLow0, fz, fx + 1.f, yLow0, fz + 1.f);
            }
            return;
        }
        // Vertical faces: full low slab + high slab on high side
        // Always draw low half
        emitSlab(fx, yLow0, fz, fx + 1.f, yLow1, fz + 1.f);
        bool highSide = false;
        if (facing == 0 && ourFace == 4) highSide = true;
        if (facing == 1 && ourFace == 5) highSide = true;
        if (facing == 2 && ourFace == 0) highSide = true;
        if (facing == 3 && ourFace == 1) highSide = true;
        // Side faces adjacent to high half also need the upper step silhouette
        bool sideOfHigh = false;
        if (facing == 0 || facing == 1) {
            // high varies Z → ±X faces see both halves
            if (ourFace == 0 || ourFace == 1) sideOfHigh = true;
        } else {
            if (ourFace == 4 || ourFace == 5) sideOfHigh = true;
        }
        if (highSide || sideOfHigh) {
            if (facing == 0)
                emitSlab(fx, yHigh0, fz + 0.5f, fx + 1.f, yHigh1, fz + 1.f);
            else if (facing == 1)
                emitSlab(fx, yHigh0, fz, fx + 1.f, yHigh1, fz + 0.5f);
            else if (facing == 2)
                emitSlab(fx + 0.5f, yHigh0, fz, fx + 1.f, yHigh1, fz + 1.f);
            else
                emitSlab(fx, yHigh0, fz, fx + 0.5f, yHigh1, fz + 1.f);
        }
        return;
    }

    // ---- BMT 7: door — thin panel; open bit 0x08 swings 90° ----
    if (cls == 7) {
        static const int kDoorFace[16] = {
            2, 3, 5, 0, 2, 3, 5, 0, 3, 5, 0, 2, 0, 2, 3, 5
        };
        int cfg = st & 0xf;
        int panelBin = kDoorFace[cfg];
        int panelOur = BinToOurFace(panelBin);
        bool open = (st & 8) != 0;
        bool upper = (st & 4) != 0; // upper half of double door
        (void)upper;
        const float th = 3.f / 16.f;
        // Closed: panel on panelOur; open: rotate to adjacent axis
        int drawOur = panelOur;
        if (open) {
            // Swing: XP↔ZP style — map to perpendicular
            static const int kSwing[6] = { 4, 5, 0, 1, 1, 0 }; // rough
            // Use facing bits: dir = st&3, open shifts
            int dir = st & 3;
            if (st & 4) dir = (dir + 1) & 3;
            else dir = (dir + 3) & 3;
            static const int kDirOur[4] = { 4, 5, 0, 1 }; // +Z -Z +X -X
            drawOur = kDirOur[dir];
        }
        if (ourFace != drawOur && ourFace != (drawOur ^ 1) &&
            !(ourFace <= 1 && drawOur <= 1) && !(ourFace >= 4 && drawOur >= 4)) {
            // Still emit on the actual panel plane only (both sides via two-sided)
        }
        // Emit thin box on drawOur plane
        if (drawOur == 0) { // +X
            emitBoxFace(fx + 1.f - th, fy, fz, fx + 1.f, fy + 1.f, fz + 1.f, ourFace, col);
        } else if (drawOur == 1) {
            emitBoxFace(fx, fy, fz, fx + th, fy + 1.f, fz + 1.f, ourFace, col);
        } else if (drawOur == 4) {
            emitBoxFace(fx, fy, fz + 1.f - th, fx + 1.f, fy + 1.f, fz + 1.f, ourFace, col);
        } else if (drawOur == 5) {
            emitBoxFace(fx, fy, fz, fx + 1.f, fy + 1.f, fz + th, ourFace, col);
        } else {
            EmitFace(out, x, y, z, ourFace, u0, v0, u1, v1, col, uvRot);
        }
        return;
    }

    // ---- BMT 8: lamp — small box attached by state&7 ----
    if (cls == 8) {
        int attach = st & 7;
        float w = (float)mat.sizeW(); if (w <= 0.f) w = 6.f;
        float h = (float)mat.sizeH(); if (h <= 0.f) h = 6.f;
        if (w > 16.f) w = 16.f;
        if (h > 16.f) h = 16.f;
        float hw = w / 32.f; // half width in cells
        float hh = h / 16.f;
        float x0, y0, z0, x1, y1, z1;
        // Default center hanging
        x0 = fx + 0.5f - hw; x1 = fx + 0.5f + hw;
        z0 = fz + 0.5f - hw; z1 = fz + 0.5f + hw;
        y0 = fy + (1.f - hh) * 0.5f; y1 = y0 + hh;
        switch (attach) {
            case 0: // XP wall
                x0 = fx + 1.f - hw * 2.f; x1 = fx + 1.f;
                y0 = fy + (1.f - hh) * 0.5f; y1 = y0 + hh;
                break;
            case 3: // XN
                x0 = fx; x1 = fx + hw * 2.f;
                y0 = fy + (1.f - hh) * 0.5f; y1 = y0 + hh;
                break;
            case 2: // ZP
                z0 = fz + 1.f - hw * 2.f; z1 = fz + 1.f;
                y0 = fy + (1.f - hh) * 0.5f; y1 = y0 + hh;
                break;
            case 5: // ZN
                z0 = fz; z1 = fz + hw * 2.f;
                y0 = fy + (1.f - hh) * 0.5f; y1 = y0 + hh;
                break;
            case 1: // YP ceiling
                y1 = fy + 1.f; y0 = y1 - hh;
                break;
            case 4: // YN floor
                y0 = fy; y1 = fy + hh;
                break;
            default:
                break;
        }
        emitBoxFace(x0, y0, z0, x1, y1, z1, ourFace, col);
        return;
    }

    // ---- BMT 9: gate — post pair + swinging panel ----
    if (cls == 9) {
        const float p0 = 6.f / 16.f, p1 = 10.f / 16.f;
        int facing = st & 3;
        bool open = (st & 8) != 0;
        // Posts always
        if (ourFace == 0 || ourFace == 1 || ourFace == 2 || ourFace == 3 ||
            ourFace == 4 || ourFace == 5) {
            // Two posts at ends along facing axis
            if (facing <= 1) {
                // posts on ±X
                emitBoxFace(fx + p0, fy, fz + p0, fx + p1, fy + 1.f, fz + p1, ourFace, col);
                emitBoxFace(fx + 1.f - p1, fy, fz + p0, fx + 1.f - p0, fy + 1.f, fz + p1, ourFace, col);
            } else {
                emitBoxFace(fx + p0, fy, fz + p0, fx + p1, fy + 1.f, fz + p1, ourFace, col);
                emitBoxFace(fx + p0, fy, fz + 1.f - p1, fx + p1, fy + 1.f, fz + 1.f - p0, ourFace, col);
            }
        }
        // Panel between posts
        const float th = 2.f / 16.f;
        if (!open) {
            if (facing <= 1) {
                // panel in XZ mid along Z thickness
                emitBoxFace(fx + p1, fy + 0.25f, fz + 0.5f - th,
                            fx + 1.f - p1, fy + 0.875f, fz + 0.5f + th, ourFace, col);
            } else {
                emitBoxFace(fx + 0.5f - th, fy + 0.25f, fz + p1,
                            fx + 0.5f + th, fy + 0.875f, fz + 1.f - p1, ourFace, col);
            }
        } else {
            // Open: panel swings to side
            if (facing <= 1) {
                emitBoxFace(fx + p1, fy + 0.25f, fz + p0,
                            fx + p1 + th, fy + 0.875f, fz + p1, ourFace, col);
            } else {
                emitBoxFace(fx + p0, fy + 0.25f, fz + p1,
                            fx + p1, fy + 0.875f, fz + p1 + th, ourFace, col);
            }
        }
        return;
    }

    // ---- BMT 10: trapdoor / roof window ----
    if (cls == 10) {
        int facing = st & 3;
        bool open = (st & 8) != 0;
        bool top = (st & 4) != 0; // flush to ceiling when closed
        const float th = 3.f / 16.f;
        if (!open) {
            float y0 = top ? (fy + 1.f - th) : fy;
            float y1 = y0 + th;
            emitBoxFace(fx, y0, fz, fx + 1.f, y1, fz + 1.f, ourFace, col);
        } else {
            // Open: vertical panel on facing side
            if (facing == 0)
                emitBoxFace(fx, fy, fz + 1.f - th, fx + 1.f, fy + 1.f, fz + 1.f, ourFace, col);
            else if (facing == 1)
                emitBoxFace(fx, fy, fz, fx + 1.f, fy + 1.f, fz + th, ourFace, col);
            else if (facing == 2)
                emitBoxFace(fx + 1.f - th, fy, fz, fx + 1.f, fy + 1.f, fz + 1.f, ourFace, col);
            else
                emitBoxFace(fx, fy, fz, fx + th, fy + 1.f, fz + 1.f, ourFace, col);
        }
        return;
    }

    // Fallback
    EmitFace(out, x, y, z, ourFace, u0, v0, u1, v1, col);
}

// AddWaterFace — kept from prior recovery (corner heights, dual YP)
void RegionMesher::EmitWaterFace(GridData& grid, MeshBuffer& out, int x, int y, int z, int face,
                                 float u0, float v0, float u1, float v1, uint32_t color) {
    float h00 = WaterCornerHeight(grid, x, y, z, 0, 0);
    float h10 = WaterCornerHeight(grid, x, y, z, 1, 0);
    float h01 = WaterCornerHeight(grid, x, y, z, 0, 1);
    float h11 = WaterCornerHeight(grid, x, y, z, 1, 1);
    float selfH = WaterHeightFrac(grid, x, y, z);
    if (selfH <= 0.f && h00 <= 0.f && h10 <= 0.f && h01 <= 0.f && h11 <= 0.f)
        return;

    PCT1Vertex v[4];
    auto set = [&](int i, float px, float py, float pz, float u, float vv) {
        v[i].x = px; v[i].y = py; v[i].z = pz;
        v[i].color = color; v[i].u = u; v[i].v = vv;
    };
    float fx = (float)x, fy = (float)y, fz = (float)z;
    auto push = [&]() { out.PushQuad(v); };

    switch (face) {
        case 0: {
            float t0 = fy + h10, t1 = fy + h11;
            float vt0 = v0 + (v1 - v0) * (1.f - h10);
            float vt1 = v0 + (v1 - v0) * (1.f - h11);
            set(0, fx+1, fy, fz,   u0, v1); set(1, fx+1, t0, fz,   u0, vt0);
            set(2, fx+1, t1, fz+1, u1, vt1); set(3, fx+1, fy, fz+1, u1, v1);
            push(); break;
        }
        case 1: {
            float t0 = fy + h01, t1 = fy + h00;
            float vt0 = v0 + (v1 - v0) * (1.f - h01);
            float vt1 = v0 + (v1 - v0) * (1.f - h00);
            set(0, fx, fy, fz+1, u0, v1); set(1, fx, t0, fz+1, u0, vt0);
            set(2, fx, t1, fz,   u1, vt1); set(3, fx, fy, fz,   u1, v1);
            push(); break;
        }
        case 2: {
            set(0, fx,   fy+h00, fz,   u0, v1);
            set(1, fx,   fy+h01, fz+1, u0, v0);
            set(2, fx+1, fy+h11, fz+1, u1, v0);
            set(3, fx+1, fy+h10, fz,   u1, v1);
            push();
            // dual-sided
            set(0, fx+1, fy+h10, fz,   u1, v1);
            set(1, fx+1, fy+h11, fz+1, u1, v0);
            set(2, fx,   fy+h01, fz+1, u0, v0);
            set(3, fx,   fy+h00, fz,   u0, v1);
            push();
            break;
        }
        case 3: {
            set(0, fx,   fy, fz+1, u0, v1); set(1, fx,   fy, fz,   u0, v0);
            set(2, fx+1, fy, fz,   u1, v0); set(3, fx+1, fy, fz+1, u1, v1);
            push(); break;
        }
        case 4: {
            float t0 = fy + h01, t1 = fy + h11;
            float vt0 = v0 + (v1 - v0) * (1.f - h01);
            float vt1 = v0 + (v1 - v0) * (1.f - h11);
            set(0, fx+1, fy, fz+1, u0, v1); set(1, fx+1, t1, fz+1, u0, vt1);
            set(2, fx,   t0, fz+1, u1, vt0); set(3, fx,   fy, fz+1, u1, v1);
            push(); break;
        }
        case 5: {
            float t0 = fy + h00, t1 = fy + h10;
            float vt0 = v0 + (v1 - v0) * (1.f - h00);
            float vt1 = v0 + (v1 - v0) * (1.f - h10);
            set(0, fx,   fy, fz, u0, v1); set(1, fx,   t0, fz, u0, vt0);
            set(2, fx+1, t1, fz, u1, vt1); set(3, fx+1, fy, fz, u1, v1);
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
        if (t == 0 && liquidType < 0) continue;

        // World liquids → layers 3/4 (water) or 5/6 (lava); still vs flow by level
        if (liquidType >= 0) {
            int level = (int)((st & 0x1c00) >> 10);
            int layer = (liquidType == 0)
                ? ((level <= 1) ? 3 : 4)
                : ((level <= 1) ? 5 : 6);
            MeshBuffer& dst = layers[layer];
            float h = WaterHeightFrac(grid, wx, wy, wz);
            if (h > 0.f) {
                for (int face = 0; face < 6; ++face) {
                    if (WaterNeedFace(grid, wx, wy, wz, face) == 0) continue;
                    float u0 = 0.f, v0 = 0.f, u1 = 1.f, v1 = 1.f;
                    uint32_t col = (liquidType == 0) ? 0xA0FFFFFF : 0xE0FF6030;
                    if (lights) {
                        uint32_t lc = lights->GetLightColor(lights->GetFaceLight(wx, wy, wz, face));
                        col = (lc & 0x00FFFFFFu) | ((liquidType == 0) ? 0xA0000000u : 0xE0000000u);
                    }
                    EmitWaterFace(grid, dst, wx, wy, wz, face, u0, v0, u1, v1, col);
                }
            }
            continue;
        }

        const Material* mat = grid.GetMaterial((int)t);
        if (!mat) continue;

        int mbi = (int)mat->prop02();
        if (mbi < 0) mbi = 0;
        if (mbi > 6) mbi = 6;
        // Binary AddBlockFace: when LeavesQuality(+0xec)==0 (Off), force layer 0
        // for leaf types 10 / 0x14 / 0x55 (All=1 MBI=1 in stock blocks.txt).
        if (leavesQ == (int)GridData::LeavesQuality::Off &&
            (t == 10 || t == 0x14 || t == 0x55))
            mbi = 0;

        MeshBuffer& dst = layers[mbi];
        // MBI 3–6: still solid block geometry (AddBlockFace / models). No liquid
        // meshing (WaterNeedFace / height field). Draw binds water/lava texture
        // for those layers — texture override only (binary layer routing).

        uint8_t cls = mat->prop01();
        if (cls == 1 || cls == 4) {
            AddCross(dst, wx, wy, wz, *mat, lights);
        } else if (cls == 2) {
            AddTorch(dst, grid, wx, wy, wz, *mat, lights);
        } else if (cls == 3) {
            AddLadder(dst, grid, wx, wy, wz, *mat, lights);
        } else if (cls == 0 || cls == 5 || cls == 6 || cls == 7 ||
                   cls == 8 || cls == 9 || cls == 10) {
            for (int face = 0; face < 6; ++face) {
                int nf = NeedFace(grid, wx, wy, wz, face);
                if (nf == 0) continue;
                AddBlockFace(dst, grid, wx, wy, wz, *mat, face, nf, lights);
            }
        } else {
            for (int face = 0; face < 6; ++face) {
                int nf = NeedFace(grid, wx, wy, wz, face);
                if (nf == 0) continue;
                AddBlockFace(dst, grid, wx, wy, wz, *mat, face, nf, lights);
            }
        }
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

