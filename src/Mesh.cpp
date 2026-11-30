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
    int selfIdx = grid.CoordToIndex(x, y, z);
    if (selfIdx < 0) return 0;
    unsigned char selfType = grid.cellTypes[selfIdx];
    if (selfType == 0) return 0;

    const Material* selfMat = grid.GetMaterial((int)selfType);
    if (!selfMat) return 1;

    const uint8_t selfBmt = selfMat->prop01();
    if (selfBmt > 10) return 0;

    // Neighbour offset (project face order)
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

    // --- BMT 1/2/3/4: solid-path tables return 0 (cross/torch/ladder handled elsewhere)
    if (selfBmt == 1 || selfBmt == 2 || selfBmt == 3 || selfBmt == 4)
        return 0;

    // --- BMT 5 fence: table → 1
    if (selfBmt == 5)
        return 1;

    // --- BMT 8 lamp: state&7 == 3 → 2 else 1  (NeedFaceXP 0x834b0)
    if (selfBmt == 8) {
        unsigned short st = (selfIdx < (int)grid.cellStates.size())
                                ? grid.cellStates[selfIdx] : 0;
        return ((st & 7) == 3) ? 2 : 1;
    }

    // --- BMT 9 gate / BMT 10 trapdoor: table → 3
    if (selfBmt == 9 || selfBmt == 10)
        return 3;

    // --- BMT 6 stairs / BMT 7 door: partial (2) until full case bodies recovered
    //     Boundary vs non-boundary differ; for now always request partial so
    //     AddBlockFace emits the step/door geometry.
    if (selfBmt == 6 || selfBmt == 7)
        return 2;

    // ========== BMT 0 (solid / slab) ==========
    // Horizontal faces: tables @ NeedFaceXP 0x835c0 / 0x83678
    // Y faces world-edge: NeedFaceYP @ 0x83982 / NeedFaceYN @ 0x848e0
    unsigned short selfSt = (selfIdx < (int)grid.cellStates.size())
                                ? grid.cellStates[selfIdx] : 0;
    const uint8_t selfHt = selfMat->height();
    const bool selfUpside = (selfSt & 4) != 0;

    // --- World-edge / missing neighbour ---
    if (nIdx < 0) {
        // NeedFaceYP (no cell above): height>0xf → 2;
        //   else (state&4)==0 → 1, upside → 2
        // NeedFaceYN (no cell below): height>0xf → 2;
        //   else (state&4)==0 → 2, upside → 1
        // Horizontal missing neighbour: partial if ht<0x10 else 1
        if (face == 2) { // +Y
            if (selfHt > 0x0f) return 2;
            return selfUpside ? 2 : 1;
        }
        if (face == 3) { // -Y
            if (selfHt > 0x0f) return 2;
            return selfUpside ? 1 : 2;
        }
        if (selfHt != 0 && selfHt < 0x10) return 2;
        return 1;
    }

    unsigned char nType = grid.cellTypes[nIdx];
    const Material* nMat = grid.GetMaterial((int)nType);
    unsigned short nSt = (nIdx < (int)grid.cellStates.size())
                             ? grid.cellStates[nIdx] : 0;

    // Air (type 0): Material height 0x10 MBI=1 after LoadMaterials → MBI!=0 path
    // returns 2 (emit). Do not special-case return 1 (that forced dark self-light
    // when AddBlockFace still branched on needFlags&2).

    // Same type + MBI==1 (glass / leaves) — 0x835c9 / 0x836e8
    if (nType == selfType && selfMat->prop02() == 1) {
        if (selfMat->allFaces()) {
            if (grid.GetLeavesQuality() != GridData::LeavesQuality::Fancy)
                return 0;
        } else {
            return 0;
        }
    }

    // Neighbour MBI != 0 → 2 (0x835d3)
    if (nMat && nMat->prop02() != 0)
        return 2;

    // Neighbour BMT != 0 → 2
    if (nMat && nMat->prop01() != 0)
        return 2;

    // Both BMT 0 — height + upside (state&4) comparison (0x835eb..0x8362a)
    //   neigh height > 0xf → cull (0)   [full-height neighbour]
    //   neigh height < self → 2
    //   else (selfSt^nSt)&4 == 0 → cull else 2
    uint8_t nHt = nMat ? nMat->height() : 0x10;
    if (nHt > 0x0f)
        return 0;
    if (nHt < selfHt)
        return 2;
    if (((selfSt ^ nSt) & 4) == 0)
        return 0;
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

// AddCross @ 0x8d750 — two crossed quads (or PushTwoSidedQuads for class 1).
// UV from mat[+0x0e]/[+0x14] (ZP U/V tile). Position offset XT/YT/ZT (signed bytes).
// Class 1: two-sided single pair; class 4: PushQuads + PushBackQuads.
void RegionMesher::AddCross(MeshBuffer& out, int x, int y, int z,
                            const Material& mat, const LightMap* lights) {
    float u0, v0, u1, v1;
    // binary uses param_4[0xe] and [0x14] = Uzp / Vzp tiles
    Texture::TileUV((int)mat.raw[0x0e], (int)mat.raw[0x14], u0, v0, u1, v1);
    // XT YT ZT are signed offsets in 1/16 cell units (char at +0x09..+0x0b)
    float ox = (float)x + (int8_t)mat.raw[0x09] / 16.f;
    float oy = (float)y + (int8_t)mat.raw[0x0a] / 16.f;
    float oz = (float)z + (int8_t)mat.raw[0x0b] / 16.f;
    uint32_t col = FaceColor(lights, x, y, z, 2);
    // Cross in XZ: plane diagonals spanning full cell height
    PCT1Vertex q[4];
    auto push = [&](float x0, float y0, float z0, float x1, float y1, float z1,
                    float x2, float y2, float z2, float x3, float y3, float z3) {
        q[0] = {x0,y0,z0,col,u0,v1}; q[1] = {x1,y1,z1,col,u0,v0};
        q[2] = {x2,y2,z2,col,u1,v0}; q[3] = {x3,y3,z3,col,u1,v1};
        out.PushQuad(q);
    };
    // Diagonal 1: (0,0)-(1,1)  and back-face for two-sided
    push(ox, oy, oz,  ox, oy+1, oz,  ox+1, oy+1, oz+1,  ox+1, oy, oz+1);
    push(ox+1, oy, oz+1,  ox+1, oy+1, oz+1,  ox, oy+1, oz,  ox, oy, oz);
    // Diagonal 2: (0,1)-(1,0)
    push(ox+1, oy, oz,  ox+1, oy+1, oz,  ox, oy+1, oz+1,  ox, oy, oz+1);
    push(ox, oy, oz+1,  ox, oy+1, oz+1,  ox+1, oy+1, oz,  ox+1, oy, oz);
}

// AddTorch @ 0x8db10 — exact binary path
// state&7 → short* table (ebx-0x1e14)[face]; PushQuads × 6.
// Mesh units: cell origin << 7, verts are absolute offsets in that space.
// UV base = tile*17-128; per-vert char deltas from table ebx+0xccc (0x12dcc0):
//   sides: (9,6)(7,6)(7,16)(9,16)  top: (9,8)(7,8)(7,6)(9,6)  bot: (9,16)(7,16)(7,14)(9,14)
// Orient tables (.data vaddr, paddr=vaddr-0x1000):
//   0 XP wall 0x12eba0, 1 YP floor 0x12dd00, 2 ZP wall 0x12ec40,
//   3 XN wall 0x12ece0, 4 YN floor 0x12dd00, 5 ZN wall 0x12ed80.
// Light: GetLightInside(...,1) → FaceColor face 2.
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

// AddLadder @ 0x8dc50
// state&7 = binary face of support (ConfigureState). Plane sits on the cell face
// toward that support:
//   XP(0) → plane near −X @ +1 mesh unit;  ZP(2) → near −Z;
//   XN(3) → near +X;  ZN(5) → near +Z.
// Light: sample the OPEN side (into the cell), not the solid wall — otherwise
// FaceColor→GetFaceLight hits the support block and the ladder goes black.
void RegionMesher::AddLadder(MeshBuffer& out, GridData& grid, int x, int y, int z,
                             const Material& mat, const LightMap* lights) {
    int idx = grid.CoordToIndex(x, y, z);
    unsigned short st = (idx >= 0 && idx < (int)grid.cellStates.size()) ? grid.cellStates[idx] : 0;
    int face = st & 7; // binary 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN
    float u0, v0, u1, v1;
    Texture::TileUV((int)mat.raw[0x0e], (int)mat.raw[0x14], u0, v0, u1, v1);

    // Project face pointing into the room (open side) for lighting:
    // XP support → open +X (proj 0); XN → open −X (1); ZP → +Z (4); ZN → −Z (5)
    int lightFace = 2;
    if (face == 0) lightFace = 0;      // open +X
    else if (face == 3) lightFace = 1; // open −X
    else if (face == 2) lightFace = 4; // open +Z
    else if (face == 5) lightFace = 5; // open −Z
    uint32_t col = FaceColor(lights, x, y, z, lightFace);

    float fx = (float)x, fy = (float)y, fz = (float)z;
    const float t = 1.f / 16.f; // ~binary +1/128, thickened for visibility

    PCT1Vertex q[4];
    auto pushTwoSided = [&](float x0, float y0, float z0, float x1, float y1, float z1,
                            float x2, float y2, float z2, float x3, float y3, float z3) {
        q[0] = {x0, y0, z0, col, u0, v1};
        q[1] = {x1, y1, z1, col, u0, v0};
        q[2] = {x2, y2, z2, col, u1, v0};
        q[3] = {x3, y3, z3, col, u1, v1};
        out.PushQuad(q);
        q[0] = {x3, y3, z3, col, u1, v1};
        q[1] = {x2, y2, z2, col, u1, v0};
        q[2] = {x1, y1, z1, col, u0, v0};
        q[3] = {x0, y0, z0, col, u0, v1};
        out.PushQuad(q);
    };

    if (face == 0) {
        // XP support → plane on −X of this cell
        pushTwoSided(fx + t, fy, fz, fx + t, fy + 1.f, fz,
                     fx + t, fy + 1.f, fz + 1.f, fx + t, fy, fz + 1.f);
    } else if (face == 3) {
        // XN support → plane on +X
        pushTwoSided(fx + 1.f - t, fy, fz + 1.f, fx + 1.f - t, fy + 1.f, fz + 1.f,
                     fx + 1.f - t, fy + 1.f, fz, fx + 1.f - t, fy, fz);
    } else if (face == 2) {
        // ZP support → plane on −Z
        pushTwoSided(fx + 1.f, fy, fz + t, fx + 1.f, fy + 1.f, fz + t,
                     fx, fy + 1.f, fz + t, fx, fy, fz + t);
    } else if (face == 5) {
        // ZN support → plane on +Z
        pushTwoSided(fx, fy, fz + 1.f - t, fx, fy + 1.f, fz + 1.f - t,
                     fx + 1.f, fy + 1.f, fz + 1.f - t, fx + 1.f, fy, fz + 1.f - t);
    } else {
        // YP/YN or unknown: default −X plane
        pushTwoSided(fx + t, fy, fz, fx + t, fy + 1.f, fz,
                     fx + t, fy + 1.f, fz + 1.f, fx + t, fy, fz + 1.f);
    }
}

// AddBlockFace @ 0x877a0 — geometry by Material class (+0x01).
// Class 0: full cube or slab (height from +0x00 / state bit 4 upside-down).
// Class 5: fence posts + bars.
// Class 6: stairs (state&3 orientation, state&4 upside-down).
// Class 7: door (state bits orientation / open / upper).
// Class 8: small lamp (inset cube).
// Class 9: fence gate.
// Class 10: trapdoor.
// Fence connect predicate from binary usage + user-confirmed solid rule:
//   BMT==5 (fence) or BMT==9 (gate), OR
//   BMT==0 && MBI==0 && Col && BH height in {0, 0x10} (full cube / air-height solid).
static bool CanFenceConnect(const Material* m) {
    if (!m) return false;
    uint8_t bmt = m->prop01();
    if (bmt == 5 || bmt == 9) return true;
    if (bmt != 0) return false;
    if (m->prop02() != 0) return false; // MBI
    if (!m->col()) return false;
    uint8_t bh = m->height();
    return bh == 0 || bh == 0x10;
}

void RegionMesher::AddBlockFace(MeshBuffer& out, GridData& grid, int x, int y, int z,
                                const Material& mat, int ourFace, int needFlags,
                                const LightMap* lights) {
    // Light: always FaceColor → GetFaceLight (neighbour + face mode).
    // Sampling self-cell when (needFlags&2)==0 made outdoor solids black:
    // solid cells hold low/zero sky; bright values live in air neighbours.
    // Restore light_outdoor_torch baseline. needFlags kept for geometry only.
    (void)needFlags;
    int idx = grid.CoordToIndex(x, y, z);
    unsigned short st = (idx >= 0 && idx < (int)grid.cellStates.size()) ? grid.cellStates[idx] : 0;
    uint8_t cls = mat.prop01();
    float u0, v0, u1, v1;
    FaceUV(mat, ourFace, u0, v0, u1, v1, st);
    uint32_t col = FaceColor(lights, x, y, z, ourFace);
    float fx = (float)x, fy = (float)y, fz = (float)z;
    // UVR bit1 (value 2): special Y-face UV corner layout (AddBlockFace local_28).
    // UVR=3 sets bits 0+1. Index with same facing as kUvrFaceTable.
    int uvRot = 0;
    if ((mat.uvr() & 2) != 0 && (ourFace == 2 || ourFace == 3))
        uvRot = UvrTableFacing((int)st & 3, mat.uvr()) | 4;

    if (cls == 0) {
        // Solid / slab — AddBlockFace class 0 @ 0x877a0.
        // Binary mesh units: cell origin <<7 (=*128), height steps *8 (=1/16 cell).
        // height from Material[+0x00] after LoadMaterials BH gate (1..16).
        // state&4 = upside-down (slab flush to cell ceiling).
        // Height adjust path only entered when height < 0x10 (binary cmp).
        int ht = (int)mat.height();
        if (ht <= 0 || ht > 16) ht = 16;
        const bool upside = (st & 4) != 0;

        // Full cell (height >= 0x10): standard face, ignore upside bit for geometry
        if (ht >= 0x10) {
            EmitFace(out, x, y, z, ourFace, u0, v0, u1, v1, col, uvRot);
            return;
        }

        // Partial height — binary adjusts face-template shorts:
        //   bottom-aligned: Y coords that are 0 stay 0; non-zero become ht*8
        //   upside: zero-coords become (0x10-ht)*8; full stay 0x80
        // World floats equivalent:
        float y0 = fy;
        float y1 = fy + (float)ht / 16.f;
        if (upside) {
            y1 = fy + 1.f;
            y0 = y1 - (float)ht / 16.f;
        }

        // Side faces (project 0/1/4/5 = ±X ±Z): scale V to slab height.
        // Binary: local_5c = local_90 - height  (tile V span reduced by ht units
        // in 0x11-per-tile fixed point) for non-Y faces when bottom-aligned;
        // upside uses (0x10-ht) offset on the other end.
        float su0 = u0, sv0 = v0, su1 = u1, sv1 = v1;
        if (ourFace == 0 || ourFace == 1 || ourFace == 4 || ourFace == 5) {
            const float frac = (float)ht / 16.f;
            if (!upside) {
                // Bottom slab: keep v1 (tile bottom), compress v0 toward v1
                sv0 = v1 + (v0 - v1) * frac;
            } else {
                // Upside slab: keep v0 (tile top), compress v1 toward v0
                sv1 = v0 + (v1 - v0) * frac;
            }
        }
        // Y faces (2/3): full UV, plane at y0 (bottom) or y1 (top) via EmitAxisFace
        EmitAxisFace(out, fx, y0, fz, fx + 1.f, y1, fz + 1.f,
                     ourFace, su0, sv0, su1, sv1, col, uvRot);
        return;
    }

    if (cls == 5) {
        // BMT=5 fence — post 6..10/16 full height; dual rails toward connectable neighbours.
        // Connection evaluated live (not meta); matches GetCellCollisionBoxArray post + arms.
        const float p0 = 6.f / 16.f, p1 = 10.f / 16.f;
        // Dual rails: lower [6,9]/16 and upper [12,15]/16 (classic EL/MCPE fence)
        const float railY[2][2] = {{6.f / 16.f, 9.f / 16.f}, {12.f / 16.f, 15.f / 16.f}};

        auto neighConnect = [&](int nx, int ny, int nz) -> bool {
            int ni = grid.CoordToIndex(nx, ny, nz);
            if (ni < 0) return false;
            const Material* nm = grid.GetMaterial((int)grid.cellTypes[ni]);
            return CanFenceConnect(nm);
        };

        // Y faces: only the post end-caps
        if (ourFace == 2 || ourFace == 3) {
            EmitAxisFace(out, fx + p0, fy, fz + p0, fx + p1, fy + 1.f, fz + p1,
                         ourFace, u0, v0, u1, v1, col);
            return;
        }

        // Side faces: always the post face for this ourFace
        EmitAxisFace(out, fx + p0, fy, fz + p0, fx + p1, fy + 1.f, fz + p1,
                     ourFace, u0, v0, u1, v1, col);

        // Rails owned by +X/+Z face passes only (avoid double from -X/-Z NeedFace).
        if (ourFace != 0 && ourFace != 4)
            return;

        auto emitRail = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
            for (int f = 0; f < 6; ++f)
                EmitAxisFace(out, x0, y0, z0, x1, y1, z1, f, u0, v0, u1, v1, col);
        };
        if (ourFace == 0) {
            if (neighConnect(x + 1, y, z)) {
                for (int r = 0; r < 2; ++r)
                    emitRail(fx + p1, fy + railY[r][0], fz + p0,
                             fx + 1.f, fy + railY[r][1], fz + p1);
            }
            if (neighConnect(x - 1, y, z)) {
                for (int r = 0; r < 2; ++r)
                    emitRail(fx, fy + railY[r][0], fz + p0,
                             fx + p0, fy + railY[r][1], fz + p1);
            }
        } else { // ourFace == 4
            if (neighConnect(x, y, z + 1)) {
                for (int r = 0; r < 2; ++r)
                    emitRail(fx + p0, fy + railY[r][0], fz + p1,
                             fx + p1, fy + railY[r][1], fz + 1.f);
            }
            if (neighConnect(x, y, z - 1)) {
                for (int r = 0; r < 2; ++r)
                    emitRail(fx + p0, fy + railY[r][0], fz,
                             fx + p1, fy + railY[r][1], fz + p0);
            }
        }
        return;
    }

    if (cls == 6) {
        // Stairs: state&3 = facing (0=+Z 1=-Z 2=+X 3=-X), state&4 = upside-down.
        int facing = st & 3;
        bool upside = (st & 4) != 0;
        // Emit two half-slabs forming a stair step relative to face.
        // Bottom half always; top half only on the high side.
        float yLow0 = upside ? fy + 0.5f : fy;
        float yLow1 = yLow0 + 0.5f;
        float yHigh0 = upside ? fy : fy + 0.5f;
        float yHigh1 = yHigh0 + 0.5f;
        // Which faces get the high step
        bool highFace = false;
        if (facing == 0 && ourFace == 4) highFace = true;      // +Z high
        if (facing == 1 && ourFace == 5) highFace = true;
        if (facing == 2 && ourFace == 0) highFace = true;
        if (facing == 3 && ourFace == 1) highFace = true;
        // Side faces: both halves with split AABB
        if (ourFace == 2 || ourFace == 3) {
            // top/bottom: full footprint at high/low height
            if (ourFace == 2) {
                EmitAxisFace(out, fx, yHigh1, fz, fx+1, yHigh1, fz+1, ourFace, u0, v0, u1, v1, col);
            } else {
                EmitAxisFace(out, fx, yLow0, fz, fx+1, yLow0, fz+1, ourFace, u0, v0, u1, v1, col);
            }
            return;
        }
        // For horizontal faces: emit low slab full, high slab on high half
        EmitAxisFace(out, fx, yLow0, fz, fx+1, yLow1, fz+1, ourFace, u0, v0, u1, v1, col);
        // high step occupies half the cell toward facing
        float hx0=fx, hx1=fx+1, hz0=fz, hz1=fz+1;
        if (facing == 0) { hz0 = fz + 0.5f; }
        else if (facing == 1) { hz1 = fz + 0.5f; }
        else if (facing == 2) { hx0 = fx + 0.5f; }
        else { hx1 = fx + 0.5f; }
        EmitAxisFace(out, hx0, yHigh0, hz0, hx1, yHigh1, hz1, ourFace, u0, v0, u1, v1, col);
        (void)highFace;
        return;
    }

    if (cls == 7) {
        // Door: thin plane; state&3 facing, bit3 open, bit4 upper half (binary-ish).
        int facing = st & 3;
        bool open = (st & 4) != 0;
        float t = 3.f / 16.f;
        if (open) {
            // swing 90° — approximate as orthogonal plane
            facing = (facing + 1) & 3;
        }
        if (facing == 0 && (ourFace == 4 || ourFace == 5))
            EmitAxisFace(out, fx, fy, fz, fx+1, fy+1, fz+t, ourFace, u0, v0, u1, v1, col);
        else if (facing == 1 && (ourFace == 4 || ourFace == 5))
            EmitAxisFace(out, fx, fy, fz+1-t, fx+1, fy+1, fz+1, ourFace, u0, v0, u1, v1, col);
        else if (facing == 2 && (ourFace == 0 || ourFace == 1))
            EmitAxisFace(out, fx, fy, fz, fx+t, fy+1, fz+1, ourFace, u0, v0, u1, v1, col);
        else if (facing == 3 && (ourFace == 0 || ourFace == 1))
            EmitAxisFace(out, fx+1-t, fy, fz, fx+1, fy+1, fz+1, ourFace, u0, v0, u1, v1, col);
        else if (ourFace == 2 || ourFace == 3) {
            // top/bottom thin strip
            if (facing <= 1)
                EmitAxisFace(out, fx, fy, (facing==0?fz:fz+1-t), fx+1, fy+1, (facing==0?fz+t:fz+1), ourFace, u0, v0, u1, v1, col);
            else
                EmitAxisFace(out, (facing==2?fx:fx+1-t), fy, fz, (facing==2?fx+t:fx+1), fy+1, fz+1, ourFace, u0, v0, u1, v1, col);
        }
        return;
    }

    if (cls == 8) {
        // Small lamp — inset cube 4/16..12/16
        float a = 4.f/16.f, b = 12.f/16.f;
        EmitAxisFace(out, fx+a, fy+a, fz+a, fx+b, fy+b, fz+b, ourFace, u0, v0, u1, v1, col);
        return;
    }

    if (cls == 9) {
        // Fence gate — similar to fence but with gate panel in middle height
        const float p0 = 6.f/16.f, p1 = 10.f/16.f;
        EmitAxisFace(out, fx+p0, fy, fz+p0, fx+p1, fy+1, fz+p1, ourFace, u0, v0, u1, v1, col);
        float yb0 = fy + 5.f/16.f, yb1 = fy + 12.f/16.f;
        int facing = st & 3;
        if ((facing <= 1 && (ourFace == 4 || ourFace == 5)) ||
            (facing >= 2 && (ourFace == 0 || ourFace == 1))) {
            EmitAxisFace(out, fx, yb0, fz, fx+1, yb1, fz+1, ourFace, u0, v0, u1, v1, col);
        }
        return;
    }

    if (cls == 10) {
        // Trapdoor: flat 3/16 slab; state&4 open → vertical against wall.
        int facing = st & 3;
        bool open = (st & 4) != 0;
        if (!open) {
            float y0 = (st & 8) ? fy + 13.f/16.f : fy;
            float y1 = y0 + 3.f/16.f;
            EmitAxisFace(out, fx, y0, fz, fx+1, y1, fz+1, ourFace, u0, v0, u1, v1, col);
        } else {
            float t = 3.f/16.f;
            if (facing == 0)
                EmitAxisFace(out, fx, fy, fz, fx+1, fy+1, fz+t, ourFace, u0, v0, u1, v1, col);
            else if (facing == 1)
                EmitAxisFace(out, fx, fy, fz+1-t, fx+1, fy+1, fz+1, ourFace, u0, v0, u1, v1, col);
            else if (facing == 2)
                EmitAxisFace(out, fx, fy, fz, fx+t, fy+1, fz+1, ourFace, u0, v0, u1, v1, col);
            else
                EmitAxisFace(out, fx+1-t, fy, fz, fx+1, fy+1, fz+1, ourFace, u0, v0, u1, v1, col);
        }
        return;
    }

    // Fallback: full face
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

