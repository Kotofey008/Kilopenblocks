#include "Lighting.h"
// Steps 1–5: LightRules + heightmap + NeoMCPE LightUpdate queue (Sky/Block) with
// budget. Mesh dirty only when a nibble actually changes (MarkRegionDirty).

#include <algorithm>
#include <cmath>
#include <cstring>
#include <queue>
#include <vector>

// =============================================================================
// LightRules
// =============================================================================
int LightRules::SignedL(const Material* m) {
    if (!m) return 0;
    uint8_t raw = m->sizeL();
    int v = (raw & 0x80) ? ((int)raw - 256) : (int)raw;
    if (v < -15) v = -15;
    if (v > 15) v = 15;
    return v;
}

int LightRules::Opacity(const GridData& grid, unsigned char type, unsigned short state) {
    // BFS absorption step. Opaque cells use op>=15 and are skipped entirely.
    // Driven by FTL lightFlags + Material L (not MBI/col binary wall).
    // Water depth: each fluid cell costs 2 sky levels (Minecraft-style), so a
    // deep column darkens once heightmap no longer seeds underwater as sky=15.
    if (type == 0) {
        if (GridData::IsWaterFluidState(state)) return 2; // water
        return 0; // air / pure lava (lava emits separately)
    }
    const Material* m = grid.GetMaterial((int)type);
    if (!m) return 15;
    uint8_t lf = m->lightFlags(); // FTL
    int L = SignedL(m);
    uint8_t cls = m->prop01();

    // Decorative non-solids never wall light even if flags missing.
    if (cls == 1 || cls == 2 || cls == 3 || cls == 4)
        return (L < 0) ? LightPack::Clamp15(-L) : 0;

    if (lf == 0)
        return 15; // fully opaque solid
    if (L > 0)
        return 0; // emitters
    if (L < 0) {
        int absL = -L;
        if (absL < 1) absL = 1;
        if (absL > 15) absL = 15;
        return absL;
    }
    // lightFlags != 0, L == 0: directional occlusion via IsLightFlowAllowed;
    // BFS only applies mild attenuation for partial geometry.
    int op;
    if ((lf & 8) != 0)
        op = 1;
    else if ((lf & 1) != 0)
        op = 0;
    else
        op = 1;
    // Waterlogged non-opaque cells still absorb like water (depth through kelp/etc.).
    if (GridData::IsWaterFluidState(state) && op < 2)
        op = 2;
    return op;
}

int LightRules::OpacityAt(const GridData& grid, int wx, int wy, int wz) {
    int cidx = grid.CoordToIndex(wx, wy, wz);
    if (cidx < 0) return 0;
    unsigned char t = grid.cellTypes[cidx];
    unsigned short st = (cidx < (int)grid.cellStates.size()) ? grid.cellStates[cidx] : 0;
    return Opacity(grid, t, st);
}

int LightRules::Emission(const GridData& grid, unsigned char type) {
    if (type == 0) return 0;
    const Material* m = grid.GetMaterial((int)type);
    int L = SignedL(m);
    return (L > 0) ? LightPack::Clamp15(L) : 0;
}

int LightRules::EmissionAt(const GridData& grid, int wx, int wy, int wz) {
    int cidx = grid.CoordToIndex(wx, wy, wz);
    if (cidx < 0) return 0;
    unsigned short st = (cidx < (int)grid.cellStates.size()) ? grid.cellStates[cidx] : 0;
    if (GridData::IsLavaFluidState(st))
        return 15;
    return Emission(grid, grid.cellTypes[cidx]);
}

// Soft canopy / absorb occluder: stops *direct* sun heightmap but still allows
// BFS light through FTL faces (Opacity uses |L|). Matches Leaves (MBI=1 All=1
// L=-1 FTL=1) and Ice (L=-2): under canopy is not IsSkyLit; darkness grows with
// path length (4 sides + top neighbour → fewer bright sources → darker).
static bool SoftSkyOccluder(const Material* m) {
    if (!m) return false;
    int L = LightRules::SignedL(m);
    if (L < 0) return true; // Leaves 1/2, Flowering Cherry, Ice, …
    // Same class without relying on L alone: translucent full-cube (MBI=1, All=1)
    // with light-pass FTL — glass is MBI=1 All=0 and stays non-occluding here.
    if (m->prop02() == 1 && m->allFaces() && (m->lightFlags() & 1) != 0)
        return true;
    return false;
}

bool LightRules::BlocksSkyHeight(const GridData& grid, unsigned char type, unsigned short state) {
    // Water (type0 + fluid bit): soft occluder — stops direct sun shaft so depth
    // attenuation (Opacity=2 per cell) can darken. Lava fluid is an emitter; do
    // not treat it as a sky occluder here.
    if (type == 0)
        return GridData::IsWaterFluidState(state);
    const Material* m = grid.GetMaterial((int)type);
    if (!m) return true;
    if (m->lightFlags() == 0) return true; // fully opaque solid
    if (SoftSkyOccluder(m)) return true;
    // Waterlogged solid still carries water state — soft-stop sun like pure water.
    if (GridData::IsWaterFluidState(state)) return true;
    return false;
}

bool LightRules::BlocksSkyAt(const GridData& grid, int cellIndex) {
    // kiloblocks UpdateSunRays stop on closed vertical FLOW_LIGHT, plus soft
    // canopy / water occluders. Water and leaves still allow LightCanCross so BFS
    // fills with Opacity step (water=2 → depth darkening).
    if (cellIndex < 0 || cellIndex >= (int)grid.cellTypes.size()) return false;
    unsigned char t = grid.cellTypes[cellIndex];
    unsigned short st = (cellIndex < (int)grid.cellStates.size())
                            ? grid.cellStates[cellIndex] : 0;
    if (t == 0) {
        // Pure water column: first surface cell stops IsSkyLit below it.
        return GridData::IsWaterFluidState(st);
    }
    int yn = grid.IsLightFlowAllowed(cellIndex, GridData::FlowYN);
    int yp = grid.IsLightFlowAllowed(cellIndex, GridData::FlowYP);
    if ((yn == 0) || (yp == 0))
        return true; // solid / slab / stairs closed vertically
    const Material* m = grid.GetMaterial((int)t);
    if (SoftSkyOccluder(m)) return true;
    if (GridData::IsWaterFluidState(st)) return true; // waterlogged
    return false;
}

bool LightRules::LightCanCross(const GridData& grid, int fromIdx, int toIdx,
                               GridData::FlowType outF, GridData::FlowType inF) {
    if (fromIdx < 0 || toIdx < 0) return false;
    return (grid.IsLightFlowAllowed(fromIdx, outF) &
            grid.IsLightFlowAllowed(toIdx, inF)) != 0;
}

// =============================================================================
bool LightUpdateBox::expandToContain(int _x0, int _y0, int _z0, int _x1, int _y1, int _z1) {
    // NeoMCPE LightUpdate::expandToContain — merge if nearly contained / adjacent.
    if (_x0 >= x0 && _y0 >= y0 && _z0 >= z0 && _x1 <= x1 && _y1 <= y1 && _z1 <= z1)
        return true;
    const int r = 1;
    if (_x0 >= x0 - r && _y0 >= y0 - r && _z0 >= z0 - r &&
        _x1 <= x1 + r && _y1 <= y1 + r && _z1 <= z1 + r) {
        int xs = x1 - x0, ys = y1 - y0, zs = z1 - z0;
        if (_x0 > x0) _x0 = x0;
        if (_y0 > y0) _y0 = y0;
        if (_z0 > z0) _z0 = z0;
        if (_x1 < x1) _x1 = x1;
        if (_y1 < y1) _y1 = y1;
        if (_z1 < z1) _z1 = z1;
        int ns = (_x1 - _x0) * (_y1 - _y0) * (_z1 - _z0);
        int os = xs * ys * zs;
        if (ns - os <= 2) {
            x0 = _x0; y0 = _y0; z0 = _z0;
            x1 = _x1; y1 = _y1; z1 = _z1;
            return true;
        }
        // still expand if overlap is useful (Lite: allow larger merges)
        x0 = _x0; y0 = _y0; z0 = _z0;
        x1 = _x1; y1 = _y1; z1 = _z1;
        return true;
    }
    return false;
}

// =============================================================================
static inline int PosModLight(int v, int m) {
    if (m <= 0) return 0;
    int r = v % m;
    if (r < 0) r += m;
    return r;
}

// Inverse of LightMap::Index ring packing (physical → world).
static void LightIndexToWorld(const LightMap& lm, int idx, int& x, int& y, int& z) {
    // Inverse of PosMod(world,size) with window at ox_: same as GridData WorldXFromRing.
    const int sx = lm.SizeX(), sy = lm.SizeY(), sz = lm.SizeZ();
    if (sx <= 0 || sy <= 0 || sz <= 0) { x = y = z = 0; return; }
    int px = idx % sx;
    int t = idx / sx;
    int ly = t % sy;
    int pz = t / sy;
    const int ringX0 = lm.BiasX(); // GridData keeps bias == PosMod(origin, size)
    const int ringZ0 = lm.BiasZ();
    const int baseX = lm.OriginX() - ringX0; // origin = base + ring0 when origin>=0
    const int baseZ = lm.OriginZ() - ringZ0;
    x = (px < ringX0 ? sx : 0) + px + baseX;
    y = ly + lm.OriginY();
    z = (pz < ringZ0 ? sz : 0) + pz + baseZ;
}

int LightMap::Index(int x, int y, int z) const {
    // Match GridData kiloblocks ring: window check + PosMod(world, size).
    int lx = x - ox_, ly = y - oy_, lz = z - oz_;
    if (lx < 0 || ly < 0 || lz < 0 || lx >= sizeX_ || ly >= sizeY_ || lz >= sizeZ_)
        return -1;
    const int px = PosModLight(x, sizeX_);
    const int pz = PosModLight(z, sizeZ_);
    return px + sizeX_ * (ly + sizeY_ * pz);
}

int LightMap::XZPhysical(int wx, int wz) const {
    if (sizeX_ <= 0 || sizeZ_ <= 0) return 0;
    return PosModLight(wx, sizeX_) + sizeX_ * PosModLight(wz, sizeZ_);
}

void LightMap::InitDefaultCurves() {
    for (int i = 0; i < 16; ++i) {
        float t = (float)i / 15.f;
        curveR_[i] = curveG_[i] = curveB_[i] = curveRow_[i] = t;
    }
}

int LightMap::GetSkyAt(int wx, int wy, int wz) const {
    int i = Index(wx, wy, wz);
    if (i < 0) {
        if (wy >= oy_ + sizeY_) return 15;
        return 0;
    }
    return LightPack::Sky(data_[(size_t)i]);
}

int LightMap::GetBlockAt(int wx, int wy, int wz) const {
    int i = Index(wx, wy, wz);
    if (i < 0) return 0;
    return LightPack::Block(data_[(size_t)i]);
}

void LightMap::SetSky(int wx, int wy, int wz, int sky) {
    int i = Index(wx, wy, wz);
    if (i < 0) return;
    int blk = LightPack::Block(data_[(size_t)i]);
    data_[(size_t)i] = LightPack::Make(sky, blk);
}

void LightMap::SetBlock(int wx, int wy, int wz, int block) {
    int i = Index(wx, wy, wz);
    if (i < 0) return;
    int sky = LightPack::Sky(data_[(size_t)i]);
    data_[(size_t)i] = LightPack::Make(sky, block);
}

bool LightMap::RebaseToGrid(GridData& grid, int oldOx, int oldOz) {
    if (data_.empty()) return false;
    if (sizeX_ != grid.sizeX || sizeY_ != grid.sizeY || sizeZ_ != grid.sizeZ)
        return false;
    if (oy_ != grid.originY) return false;

    const int newOx = grid.originX;
    const int newOz = grid.originZ;
    // Sync ring bias from grid — overlap light stays in physical slots.
    biasX_ = grid.BiasX();
    biasZ_ = grid.BiasZ();
    ox_ = newOx;
    oz_ = newOz;
    if (newOx == oldOx && newOz == oldOz)
        return true;

    // Clear light for entering columns only (matches GridData::ClearColumnCells).
    // Do NOT enqueue here then clear — that discarded every sky job (streamed
    // columns stayed black until full Init on app resume). Content arrives in
    // ProcessStreaming *after* rebase; light is applied via UpdateColumnSunRays.
    updates_.clear();
    const int rsx = sizeX_, rsy = sizeY_, rsz = sizeZ_;
    const int rxCount = (rsx + 15) / 16;
    const int rzCount = (rsz + 15) / 16;
    for (int rz = 0; rz < rzCount; ++rz) {
        for (int rx = 0; rx < rxCount; ++rx) {
            const int wx = newOx + rx * 16;
            const int wz = newOz + rz * 16;
            if (wx >= oldOx && wx < oldOx + rsx && wz >= oldOz && wz < oldOz + rsz)
                continue;
            for (int lz = 0; lz < 16; ++lz) {
                for (int lx = 0; lx < 16; ++lx) {
                    const int x = wx + lx, z = wz + lz;
                    for (int y = oy_; y < oy_ + rsy; ++y) {
                        int i = Index(x, y, z);
                        if (i >= 0) data_[(size_t)i] = 0;
                    }
                    // skyHeight_ is physical PosMod — same slot as data_ XZ
                    if (!skyHeight_.empty()) {
                        const size_t si = (size_t)XZPhysical(x, z);
                        if (si < skyHeight_.size()) skyHeight_[si] = 0;
                    }
                }
            }
        }
    }
    return true;
}


void LightMap::Init(GridData& grid) {
    // Lightmap tracks the *resident window* only (same as GridData sizeX/Y/Z).
    // Never fall back to full logical world bounds — that OOMs on 512+ worlds
    // (std::bad_alloc → abort with fno-exceptions / uncaught).
    ox_ = grid.originX;
    oy_ = grid.originY;
    oz_ = grid.originZ;
    biasX_ = grid.BiasX();
    biasZ_ = grid.BiasZ();
    sizeX_ = grid.sizeX;
    sizeY_ = grid.sizeY;
    sizeZ_ = grid.sizeZ;

    // Cap to Far draw-distance window (binary kGridDataSizes[3] = 192×128×192).
    // Anything larger is a bug in caller (InitDimensionsFromWorldBounds / Play).
    static const int kMaxResX = 192;
    static const int kMaxResY = 256;
    static const int kMaxResZ = 192;
    if (sizeX_ <= 0 || sizeX_ > kMaxResX) sizeX_ = kMaxResX;
    if (sizeY_ <= 0 || sizeY_ > kMaxResY) sizeY_ = kMaxResY;
    if (sizeZ_ <= 0 || sizeZ_ > kMaxResZ) sizeZ_ = kMaxResZ;

    const size_t n = (size_t)sizeX_ * (size_t)sizeY_ * (size_t)sizeZ_;
    const size_t nXZ = (size_t)sizeX_ * (size_t)sizeZ_;
    data_.assign(n, 0);
    skyHeight_.assign(nXZ, (uint16_t)sizeY_);
    updates_.clear();
    dirty_ = true;
    InitDefaultCurves();
    brightnessApplied_ = -1.f;
    UpdateLightMap();
    RebuildHeightmap(grid);
    PropagateBlockLights(grid);
}

void LightMap::RecalcHeightColumn(GridData& grid, int wx, int wz) {
    // wx/wz = WORLD. Storage index = PosMod (aligned with data_ / GridData ring).
    int lx = wx - ox_, lz = wz - oz_;
    if (lx < 0 || lz < 0 || lx >= sizeX_ || lz >= sizeZ_) return;
    int y = sizeY_;
    while (y > 0) {
        int wy = (y - 1) + oy_;
        int cidx = grid.CoordToIndex(wx, wy, wz);
        // Directional vertical light flow (slabs/stairs/doors) — not Opacity>=15.
        if (cidx >= 0 && LightRules::BlocksSkyAt(grid, cidx))
            break;
        --y;
    }
    if (skyHeight_.empty()) return;
    const size_t si = (size_t)XZPhysical(wx, wz);
    if (si < skyHeight_.size())
        skyHeight_[si] = (uint16_t)y;
}

void LightMap::RebuildHeightmap(GridData& grid) {
    if (sizeX_ <= 0 || sizeZ_ <= 0) return;
    skyHeight_.assign((size_t)sizeX_ * (size_t)sizeZ_, 0);
    // Iterate resident window in WORLD space so PosMod slots match cells.
    for (int wz = oz_; wz < oz_ + sizeZ_; ++wz)
        for (int wx = ox_; wx < ox_ + sizeX_; ++wx)
            RecalcHeightColumn(grid, wx, wz);
}

int LightMap::GetSkyHeightLocal(int lx, int lz) const {
    // Compat: local window offsets → world.
    return GetSkyHeightWorld(lx + ox_, lz + oz_);
}

int LightMap::GetSkyHeightWorld(int wx, int wz) const {
    int lx = wx - ox_, lz = wz - oz_;
    if (lx < 0 || lz < 0 || lx >= sizeX_ || lz >= sizeZ_ || skyHeight_.empty())
        return sizeY_;
    const size_t si = (size_t)XZPhysical(wx, wz);
    if (si >= skyHeight_.size()) return sizeY_;
    return (int)skyHeight_[si];
}

bool LightMap::IsSkyLit(int wx, int wy, int wz) const {
    if (wy >= oy_ + sizeY_) return true;
    if (wy < oy_) return false;
    int lx = wx - ox_, lz = wz - oz_;
    if (lx < 0 || lz < 0 || lx >= sizeX_ || lz >= sizeZ_) return true;
    int ly = wy - oy_;
    return ly >= GetSkyHeightWorld(wx, wz);
}

// =============================================================================
// Queue
// =============================================================================
void LightMap::Enqueue(LightLayer layer, int x0, int y0, int z0, int x1, int y1, int z1) {
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    if (z0 > z1) std::swap(z0, z1);
    // Clamp to lightmap world bounds
    int wx0 = ox_, wy0 = oy_, wz0 = oz_;
    int wx1 = ox_ + sizeX_ - 1, wy1 = oy_ + sizeY_ - 1, wz1 = oz_ + sizeZ_ - 1;
    if (x0 < wx0) x0 = wx0;
    if (y0 < wy0) y0 = wy0;
    if (z0 < wz0) z0 = wz0;
    if (x1 > wx1) x1 = wx1;
    if (y1 > wy1) y1 = wy1;
    if (z1 > wz1) z1 = wz1;
    if (x0 > x1 || y0 > y1 || z0 > z1) return;

    for (size_t i = 0; i < updates_.size(); ++i) {
        if (updates_[i].layer != layer) continue;
        if (updates_[i].expandToContain(x0, y0, z0, x1, y1, z1))
            return;
    }
    LightUpdateBox b;
    b.layer = layer;
    b.x0 = x0; b.y0 = y0; b.z0 = z0;
    b.x1 = x1; b.y1 = y1; b.z1 = z1;
    updates_.push_back(b);
}

void LightMap::OnBlockChange(GridData& grid, int wx, int wy, int wz, int emitRadius) {
    int lx = wx - ox_, lz = wz - oz_;
    if (lx >= 0 && lz >= 0 && lx < sizeX_ && lz < sizeZ_)
        RecalcHeightColumn(grid, wx, wz);

    // Sky queue (pad ±16 for chunk seam). ProcessLightQueue re-queues until done.
    int R = emitRadius > 0 ? emitRadius : 2;
    if (R < 16) R = 16;
    Enqueue(LightLayer::Sky, wx - R, oy_, wz - R, wx + R, oy_ + sizeY_ - 1, wz + R);
    // Block: emitters need full L=15 falloff box (±15). Old threshold
    // emitRadius>=8 → 15 else 2 left mid-range emitters under-queued; also
    // budgeted BFS without re-enqueue stopped ~radius 8.
    int br = (emitRadius > 0) ? 15 : 2;
    if (emitRadius > br) br = emitRadius;
    if (br > 15) br = 15;
    Enqueue(LightLayer::Block, wx - br, wy - br, wz - br, wx + br, wy + br, wz + br);
}

int LightMap::RunUpdate(GridData& grid, const LightUpdateBox& box, int cellBudget) {
    int xd = (box.x1 - box.x0) + 1;
    int yd = (box.y1 - box.y0) + 1;
    int zd = (box.z1 - box.z0) + 1;
    int size = xd * yd * zd;
    // Was 16*16*128 — a ±15 XYZ box is fine, but any taller strip
    // (XZ radius × full height) exceeded the cap and RunUpdate became a no-op.
    if (size > 192 * 128 * 192) return 0;

    static const int dx[6] = {1,-1,0,0,0,0};
    static const int dy[6] = {0,0,1,-1,0,0};
    static const int dz[6] = {0,0,0,0,1,-1};

    // ----- Sky: NeoMCPE horizontal+vertical flood (tunnel mouth daylight) -----
    // Previous path only rewrote cells once in AABB order; sky from an open
    // neighbour often arrived after the dark cell was already finalized at 0.
    // Use a priority-style multi-pass / BFS so light walks into caves.
    if (box.layer == LightLayer::Sky) {
        // Heightmap for columns in box (IsSkyLit) — world coords → PosMod skyHeight_
        for (int z = box.z0; z <= box.z1; ++z)
            for (int x = box.x0; x <= box.x1; ++x) {
                int lx = x - ox_, lz = z - oz_;
                if (lx >= 0 && lz >= 0 && lx < sizeX_ && lz < sizeZ_)
                    RecalcHeightColumn(grid, x, z);
            }

        // Seed: sky-lit cells → 15; opaque → 0; others keep current as starting point
        std::queue<int> q;
        auto tryPush = [&](int wx, int wy, int wz) {
            int i = Index(wx, wy, wz);
            if (i < 0) return;
            q.push(i);
        };

        // Seed must finish for the whole box — isSkyLit depends on full heightmap.
        // Counting seed toward cellBudget made ±16×Y boxes never leave the first
        // 600 cells, and re-queue alone could not progress. Budget applies to BFS only.
        int visited = 0;
        for (int x = box.x0; x <= box.x1; ++x)
            for (int z = box.z0; z <= box.z1; ++z)
                for (int y = box.y0; y <= box.y1; ++y) {
                    int i = Index(x, y, z);
                    if (i < 0) continue;
                    int op = LightRules::OpacityAt(grid, x, y, z);
                    int cur = LightPack::Sky(data_[(size_t)i]);
                    int next;
                    // Heightmap seed is authoritative for direct sun/shadow:
                    // opaque → 0, open to sky → 15, under occluder → 0.
                    // BFS below only RAISES into enclosed volumes (caves).
                    // Keeping "cur" for !IsSkyLit broke place-block shadows:
                    // cells that were 15 stayed 15 after a solid was placed on top
                    // until full Init on app resume.
                    if (op >= 15)
                        next = 0;
                    else if (IsSkyLit(x, y, z))
                        next = 15;
                    else
                        next = 0;
                    if (next != cur) {
                        SetSky(x, y, z, next);
                        grid.MarkRegionDirty(x, y, z);
                    }
                    if (LightPack::Sky(data_[(size_t)i]) > 0)
                        q.push(i);
                }

        // BFS: spread sky into non-sky-lit cells (horizontal entrance blend)
        while (!q.empty() && visited < cellBudget) {
            int idx = q.front();
            q.pop();
            int level = LightPack::Sky(data_[(size_t)idx]);
            if (level <= 1) continue;
            int x = 0, y = 0, z = 0;
            LightIndexToWorld(*this, idx, x, y, z);
            static const GridData::FlowType kOutF[6] = {
                GridData::FlowXP, GridData::FlowXN, GridData::FlowYP,
                GridData::FlowYN, GridData::FlowZP, GridData::FlowZN
            };
            static const GridData::FlowType kInF[6] = {
                GridData::FlowXN, GridData::FlowXP, GridData::FlowYN,
                GridData::FlowYP, GridData::FlowZN, GridData::FlowZP
            };
            int fromIdx = grid.CoordToIndex(x, y, z);
            for (int d = 0; d < 6; ++d) {
                int nx = x + dx[d], ny = y + dy[d], nz = z + dz[d];
                // Allow one cell past box so light reaches tunnel just outside AABB
                if (nx < box.x0 - 1 || nx > box.x1 + 1) continue;
                if (ny < box.y0 - 1 || ny > box.y1 + 1) continue;
                if (nz < box.z0 - 1 || nz > box.z1 + 1) continue;
                int ni = Index(nx, ny, nz);
                if (ni < 0) continue;
                int toIdx = grid.CoordToIndex(nx, ny, nz);
                if (!LightRules::LightCanCross(grid, fromIdx, toIdx, kOutF[d], kInF[d]))
                    continue;
                int op = LightRules::OpacityAt(grid, nx, ny, nz);
                if (op >= 15) continue;
                int step = (op <= 0) ? 1 : op;
                int nl = LightPack::SaturateSub(level, step);
                int cur = LightPack::Sky(data_[(size_t)ni]);
                if (nl > cur) {
                    SetSky(nx, ny, nz, nl);
                    grid.MarkRegionDirty(nx, ny, nz);
                    q.push(ni);
                }
                ++visited;
                if (visited >= cellBudget) break;
            }
        }

        // Incomplete BFS must be continued next frame. Dropping the box left
        // sky permanently dark until full Init (app resume) — place/break and
        // streamed columns never finished under a 600-cell budget.
        if (!q.empty() || visited >= cellBudget)
            return visited | 0x40000000; // high bit = incomplete
        return visited;
    }

    // ----- Block layer: same NeoMCPE cell formula + BFS -----
    int visited = 0;
    std::queue<int> q;
    for (int x = box.x0; x <= box.x1 && visited < cellBudget; ++x)
        for (int z = box.z0; z <= box.z1 && visited < cellBudget; ++z)
            for (int y = box.y0; y <= box.y1 && visited < cellBudget; ++y) {
                ++visited;
                int i = Index(x, y, z);
                if (i < 0) continue;
                int op = LightRules::OpacityAt(grid, x, y, z);
                int emit = LightRules::EmissionAt(grid, x, y, z);
                int old = LightPack::Block(data_[(size_t)i]);
                int next = (op >= 15) ? 0 : emit;
                if (next != old && next >= old) {
                    // only raise here; decrease path via full recompute below
                }
                // Recompute from emit + will BFS from emitters
                if (emit > 0) {
                    if (emit != old) {
                        SetBlock(x, y, z, emit);
                        if (emit != old) grid.MarkRegionDirty(x, y, z);
                    }
                    q.push(i);
                } else if (op >= 15 && old != 0) {
                    SetBlock(x, y, z, 0);
                    grid.MarkRegionDirty(x, y, z);
                }
            }

    // Decrease pass: for non-emit cells in box, recompute max(neighbors)-step
    for (int x = box.x0; x <= box.x1 && visited < cellBudget; ++x)
        for (int z = box.z0; z <= box.z1 && visited < cellBudget; ++z)
            for (int y = box.y0; y <= box.y1 && visited < cellBudget; ++y) {
                ++visited;
                int i = Index(x, y, z);
                if (i < 0) continue;
                int op = LightRules::OpacityAt(grid, x, y, z);
                int emit = LightRules::EmissionAt(grid, x, y, z);
                if (emit > 0 || op >= 15) continue;
                int best = 0;
                for (int d = 0; d < 6; ++d) {
                    int n = GetBlockAt(x + dx[d], y + dy[d], z + dz[d]);
                    if (n > best) best = n;
                }
                int step = (op <= 0) ? 1 : op;
                int target = LightPack::SaturateSub(best, step);
                int old = LightPack::Block(data_[(size_t)i]);
                if (target != old) {
                    SetBlock(x, y, z, target);
                    grid.MarkRegionDirty(x, y, z);
                    if (target > 0) q.push(i);
                }
            }

    while (!q.empty() && visited < cellBudget) {
        int idx = q.front();
        q.pop();
        int level = LightPack::Block(data_[(size_t)idx]);
        if (level <= 1) continue;
        int x = 0, y = 0, z = 0;
        LightIndexToWorld(*this, idx, x, y, z);
        static const GridData::FlowType kOutF[6] = {
            GridData::FlowXP, GridData::FlowXN, GridData::FlowYP,
            GridData::FlowYN, GridData::FlowZP, GridData::FlowZN
        };
        static const GridData::FlowType kInF[6] = {
            GridData::FlowXN, GridData::FlowXP, GridData::FlowYN,
            GridData::FlowYP, GridData::FlowZN, GridData::FlowZP
        };
        int fromIdx = grid.CoordToIndex(x, y, z);
        for (int d = 0; d < 6; ++d) {
            int nx = x + dx[d], ny = y + dy[d], nz = z + dz[d];
            if (nx < box.x0 - 1 || nx > box.x1 + 1) continue;
            if (ny < box.y0 - 1 || ny > box.y1 + 1) continue;
            if (nz < box.z0 - 1 || nz > box.z1 + 1) continue;
            int ni = Index(nx, ny, nz);
            if (ni < 0) continue;
            int toIdx = grid.CoordToIndex(nx, ny, nz);
            if (!LightRules::LightCanCross(grid, fromIdx, toIdx, kOutF[d], kInF[d]))
                continue;
            int op = LightRules::OpacityAt(grid, nx, ny, nz);
            if (op >= 15) continue;
            int step = (op <= 0) ? 1 : op;
            int nl = LightPack::SaturateSub(level, step);
            int cur = LightPack::Block(data_[(size_t)ni]);
            if (nl > cur) {
                SetBlock(nx, ny, nz, nl);
                grid.MarkRegionDirty(nx, ny, nz);
                q.push(ni);
            }
            ++visited;
        }
    }
    // Incomplete block flood: do not re-queue (same FPS trap as sky).
    return visited;
}

int LightMap::ProcessLightQueue(GridData& grid, int maxCells) {
    if (updates_.empty() || maxCells <= 0) return 0;
    int processed = 0;
    // Prefer finishing sky (streamed columns / dig shadows) over starving it at 50/50.
    int skyBudget = (maxCells * 2) / 3;
    int blockBudget = maxCells - skyBudget;

    auto drainLayer = [&](LightLayer layer, int budget) {
        int left = budget;
        int guard = 32;
        while (left > 0 && guard-- > 0) {
            int found = -1;
            for (size_t i = 0; i < updates_.size(); ++i) {
                if (updates_[i].layer == layer) { found = (int)i; break; }
            }
            if (found < 0) break;
            LightUpdateBox box = updates_[(size_t)found];
            updates_.erase(updates_.begin() + found);
            int v = RunUpdate(grid, box, left);
            const bool incomplete = (v & 0x40000000) != 0;
            v &= 0x3FFFFFFF;
            if (v < 0) v = 0;
            left -= v;
            processed += v;
            if (incomplete) {
                // Budgeted BFS could not finish. Re-queue alone + heightmap seed
                // that forces !IsSkyLit→0 undoes partial BFS every frame, so the
                // box never converges → permanent wrong sky until resume Init.
                // Finish this box with the same unbounded PropagateSky used by
                // Init / UpdateColumnSunRays / place-break.
                if (box.layer == LightLayer::Sky && !data_.empty()) {
                    int lx0 = box.x0 - ox_, lx1 = box.x1 - ox_ + 1;
                    int lz0 = box.z0 - oz_, lz1 = box.z1 - oz_ + 1;
                    if (lx0 < 0) lx0 = 0;
                    if (lz0 < 0) lz0 = 0;
                    if (lx1 > sizeX_) lx1 = sizeX_;
                    if (lz1 > sizeZ_) lz1 = sizeZ_;
                    PropagateSky(grid, lx0, lx1, 0, sizeY_, lz0, lz1);
                    for (int z = lz0; z < lz1; z += 16)
                        for (int x = lx0; x < lx1; x += 16)
                            grid.MarkRegionDirty(x + ox_, 0, z + oz_);
                } else {
                    updates_.push_back(box);
                }
                break;
            }
        }
        return left;
    };
    int leftover = drainLayer(LightLayer::Sky, skyBudget);
    drainLayer(LightLayer::Block, blockBudget + (leftover > 0 ? leftover : 0));
    return processed;
}

void LightMap::PropagateSky(GridData& grid, int lx0, int lx1, int ly0, int ly1, int lz0, int lz1) {
    // kiloblocks-style sky:
    //  1) Direct sun only in open columns above first vertical occluder (heightmap).
    //  2) Opaque cells store sky=0 but do NOT wipe the rest of the column.
    //  3) Full BFS: each air step sky = max(neighbors)−1 (via SaturateSub level,1).
    //     Surrounded cells only receive light along air paths → recursively darker
    //     (cave / room enclosure), matching original "4-side" darkening cascade.
    if (ly0 < 0) ly0 = 0;
    if (ly1 > sizeY_) ly1 = sizeY_;
    if (lx0 < 0) lx0 = 0;
    if (lz0 < 0) lz0 = 0;
    if (lx1 > sizeX_) lx1 = sizeX_;
    if (lz1 > sizeZ_) lz1 = sizeZ_;
    if (lx0 >= lx1 || lz0 >= lz1 || ly0 >= ly1) return;

    static const int dx[6] = {1,-1,0,0,0,0};
    static const int dy[6] = {0,0,1,-1,0,0};
    static const int dz[6] = {0,0,0,0,1,-1};
    static const GridData::FlowType kOutF[6] = {
        GridData::FlowXP, GridData::FlowXN, GridData::FlowYP,
        GridData::FlowYN, GridData::FlowZP, GridData::FlowZN
    };
    static const GridData::FlowType kInF[6] = {
        GridData::FlowXN, GridData::FlowXP, GridData::FlowYN,
        GridData::FlowYP, GridData::FlowZN, GridData::FlowZP
    };

    // --- Phase 1: heightmap + direct sun seed (no column wipe) ---
    // data_ is ring-addressed via Index(world); never use linear local idx when
    // bias != 0 (streamed large worlds). That wrote sky into the wrong slots →
    // black columns after SetView while 128³ (bias=0) still looked fine.
    std::queue<int> q;
    for (int z = lz0; z < lz1; ++z) {
        for (int x = lx0; x < lx1; ++x) {
            int wx = x + ox_, wz = z + oz_;
            RecalcHeightColumn(grid, wx, wz);
            for (int y = ly0; y < ly1; ++y) {
                int wy = y + oy_;
                int idx = Index(wx, wy, wz);
                if (idx < 0) continue;
                int blk = LightPack::Block(data_[(size_t)idx]);
                int op = LightRules::OpacityAt(grid, wx, wy, wz);
                int sky;
                if (op >= 15)
                    sky = 0; // solid cell
                else if (IsSkyLit(wx, wy, wz))
                    sky = 15; // open to sky
                else
                    sky = 0; // under/behind occluder — BFS fills from sides
                data_[(size_t)idx] = LightPack::Make(sky, blk);
                if (sky > 0)
                    q.push(idx);
            }
        }
    }

    // --- Phase 2: unbounded BFS (init / column rebuild must finish) ---
    while (!q.empty()) {
        int idx = q.front();
        q.pop();
        int level = LightPack::Sky(data_[(size_t)idx]);
        if (level <= 1) continue;
        int x = 0, y = 0, z = 0;
        LightIndexToWorld(*this, idx, x, y, z);
        int fromIdx = grid.CoordToIndex(x, y, z);
        for (int d = 0; d < 6; ++d) {
            int nx = x + dx[d], ny = y + dy[d], nz = z + dz[d];
            int ni = Index(nx, ny, nz);
            if (ni < 0) continue;
            // stay inside requested local window (world → local already in Index)
            int lx = nx - ox_, ly = ny - oy_, lz = nz - oz_;
            if (lx < lx0 || lx >= lx1 || ly < ly0 || ly >= ly1 || lz < lz0 || lz >= lz1)
                continue;
            int toIdx = grid.CoordToIndex(nx, ny, nz);
            if (!LightRules::LightCanCross(grid, fromIdx, toIdx, kOutF[d], kInF[d]))
                continue;
            int op = LightRules::OpacityAt(grid, nx, ny, nz);
            if (op >= 15) continue;
            int step = (op <= 0) ? 1 : op;
            int nl = LightPack::SaturateSub(level, step);
            int cur = LightPack::Sky(data_[(size_t)ni]);
            if (nl > cur) {
                int blk = LightPack::Block(data_[(size_t)ni]);
                data_[(size_t)ni] = LightPack::Make(nl, blk);
                q.push(ni);
            }
        }
    }
}

void LightMap::PropagateBlock(GridData& grid, int lx0, int lx1, int ly0, int ly1, int lz0, int lz1) {
    // All data_ access via Index(world) — ring-safe (same bug class as PropagateSky).
    for (int z = lz0; z < lz1; ++z)
        for (int y = ly0; y < ly1; ++y)
            for (int x = lx0; x < lx1; ++x) {
                int wx = x + ox_, wy = y + oy_, wz = z + oz_;
                int idx = Index(wx, wy, wz);
                if (idx < 0) continue;
                int sky = LightPack::Sky(data_[(size_t)idx]);
                data_[(size_t)idx] = LightPack::Make(sky, 0);
            }

    std::queue<int> q;
    auto inRLocal = [&](int lx, int ly, int lz) {
        return lx >= lx0 && lx < lx1 && ly >= ly0 && ly < ly1 && lz >= lz0 && lz < lz1;
    };
    auto setBlkWorld = [&](int wx, int wy, int wz, int blk) {
        blk = LightPack::Clamp15(blk);
        int idx = Index(wx, wy, wz);
        if (idx < 0) return;
        int sky = LightPack::Sky(data_[(size_t)idx]);
        int cur = LightPack::Block(data_[(size_t)idx]);
        if (blk > cur) {
            data_[(size_t)idx] = LightPack::Make(sky, blk);
            q.push(idx);
        }
    };

    for (int z = lz0; z < lz1; ++z)
        for (int y = ly0; y < ly1; ++y)
            for (int x = lx0; x < lx1; ++x) {
                int wx = x + ox_, wy = y + oy_, wz = z + oz_;
                int emit = LightRules::EmissionAt(grid, wx, wy, wz);
                if (emit > 0) setBlkWorld(wx, wy, wz, emit);
            }

    static const int dx[6] = {1,-1,0,0,0,0};
    static const int dy[6] = {0,0,1,-1,0,0};
    static const int dz[6] = {0,0,0,0,1,-1};
    while (!q.empty()) {
        int idx = q.front();
        q.pop();
        int level = LightPack::Block(data_[(size_t)idx]);
        if (level <= 1) continue;
        int x = 0, y = 0, z = 0;
        LightIndexToWorld(*this, idx, x, y, z);
        for (int d = 0; d < 6; ++d) {
            int nx = x + dx[d], ny = y + dy[d], nz = z + dz[d];
            int nlx = nx - ox_, nly = ny - oy_, nlz = nz - oz_;
            if (!inRLocal(nlx, nly, nlz)) continue;
            int op = LightRules::OpacityAt(grid, nx, ny, nz);
            if (op >= 15) continue;
            // Exactly −1 per cell through any non-solid (MC/kiloblocks).
            int nl = LightPack::SaturateSub(level, 1);
            setBlkWorld(nx, ny, nz, nl);
        }
    }
}

void LightMap::PropagateBlockLights(GridData& grid) {
    updates_.clear();
    RebuildHeightmap(grid);
    PropagateSky(grid, 0, sizeX_, 0, sizeY_, 0, sizeZ_);
    PropagateBlock(grid, 0, sizeX_, 0, sizeY_, 0, sizeZ_);
}

void LightMap::PropagateBlockLightsLocal(GridData& grid, int minX, int maxX, int minY, int maxY,
                                         int minZ, int maxZ) {
    // Place/break / toggle local dirty AABB (from NoteLightDirty).
    //
    // L>0 (torch/lamp) path cost:
    //   NoteLightDirty used hard-coded radius 15, then this expanded ±15 *again*
    //   and built sky from that huge AABB → PropagateSky over many columns +
    //   MarkRegionDirty on the whole block box every torch toggle.
    // Fix: block box = dirty AABB as-is (radius = actual sizeL); sky always only
    // the edit centre column ±1 neighbour (emitters rarely occlude sky; solids
    // still get a tight shaft update). Stream path untouched.
    int y0 = minY, y1 = maxY - 1;
    if (y1 < y0) y1 = y0;

    int cx = (minX + maxX) / 2;
    int cy = (y0 + y1) / 2;
    int cz = (minZ + maxZ) / 2;

    // Block-light box: use NoteLightDirty AABB directly (already ±L or ±2).
    // Do not re-inflate to ±15 — that doubled work for every emitter edit.
    int wx0 = minX, wx1 = maxX;
    int wy0 = minY, wy1 = maxY;
    int wz0 = minZ, wz1 = maxZ;
    // Ensure at least a 1-cell thick box around the centre.
    if (wx1 <= wx0) { wx0 = cx; wx1 = cx + 1; }
    if (wy1 <= wy0) { wy0 = cy; wy1 = cy + 1; }
    if (wz1 <= wz0) { wz0 = cz; wz1 = cz + 1; }

    int bx0 = wx0 - ox_; if (bx0 < 0) bx0 = 0;
    int bx1 = wx1 - ox_; if (bx1 > sizeX_) bx1 = sizeX_;
    int by0 = wy0 - oy_; if (by0 < 0) by0 = 0;
    int by1 = wy1 - oy_; if (by1 > sizeY_) by1 = sizeY_;
    int bz0 = wz0 - oz_; if (bz0 < 0) bz0 = 0;
    int bz1 = wz1 - oz_; if (bz1 > sizeZ_) bz1 = sizeZ_;
    if (bx0 >= bx1 || by0 >= by1 || bz0 >= bz1) return;

    // Drop overlapping Block queue jobs (we rebuild block sync below). Keep Sky
    // jobs from stream RefreshColumnSky — they are independent columns.
    {
        std::vector<LightUpdateBox> keep;
        keep.reserve(updates_.size());
        const int areaX0 = bx0 + ox_ - 16, areaZ0 = bz0 + oz_ - 16;
        const int areaX1 = bx1 + ox_ + 15, areaZ1 = bz1 + oz_ + 15;
        for (size_t i = 0; i < updates_.size(); ++i) {
            const LightUpdateBox& u = updates_[i];
            if (u.layer == LightLayer::Block) {
                if (u.x1 < areaX0 || u.x0 > areaX1 || u.z1 < areaZ0 || u.z0 > areaZ1)
                    keep.push_back(u);
                continue;
            }
            keep.push_back(u);
        }
        updates_.swap(keep);
    }

    // Wipe + re-seed emitters + BFS inside the L-radius box (necessary for
    // correct torch remove/place). This is the remaining L>0 cost — cannot skip.
    PropagateBlock(grid, bx0, bx1, by0, by1, bz0, bz1);

    // Sky / heightmap: ALWAYS the edit centre column ± one neighbour column,
    // never the full emitter AABB. Torch/lamp L>0 made minX..maxX span ~31 cells
    // so the old sky window rivalled a stream mini-Init on every toggle.
    int skyWx0 = (cx & ~15) - 16;
    int skyWz0 = (cz & ~15) - 16;
    int skyWx1 = (cx & ~15) + 32;
    int skyWz1 = (cz & ~15) + 32;
    int sx0 = skyWx0 - ox_; if (sx0 < 0) sx0 = 0;
    int sz0 = skyWz0 - oz_; if (sz0 < 0) sz0 = 0;
    int sx1 = skyWx1 - ox_; if (sx1 > sizeX_) sx1 = sizeX_;
    int sz1 = skyWz1 - oz_; if (sz1 > sizeZ_) sz1 = sizeZ_;
    if (sx0 < sx1 && sz0 < sz1)
        PropagateSky(grid, sx0, sx1, 0, sizeY_, sz0, sz1);

    auto markCol = [&](int worldX, int worldZ) {
        grid.MarkRegionDirty(worldX, 0, worldZ);
    };
    // Sky columns (occlusion / shaft under solids + rim).
    if (sx0 < sx1 && sz0 < sz1) {
        for (int z = sz0; z < sz1; z += 16)
            for (int x = sx0; x < sx1; x += 16)
                markCol(x + ox_, z + oz_);
    }
    // Block-light columns so torch colour reaches walls within L.
    // Cap step keeps marks on 16-aligned region keys only (already stepped).
    for (int z = bz0; z < bz1; z += 16)
        for (int x = bx0; x < bx1; x += 16)
            markCol(x + ox_, z + oz_);
}

void LightMap::RefreshColumnSky(GridData& grid, int worldOx, int worldOz, int colsX, int colsZ) {
    // Enqueue expanded sky (seam pad). Prefer UpdateColumnSunRays after stream-in.
    const int pad = 16;
    const int spanX = (colsX > 0 ? colsX * 16 : 16);
    const int spanZ = (colsZ > 0 ? colsZ * 16 : 16);
    int x0 = worldOx - pad;
    int z0 = worldOz - pad;
    int x1 = worldOx + spanX + pad - 1;
    int z1 = worldOz + spanZ + pad - 1;
    Enqueue(LightLayer::Sky, x0, oy_, z0, x1, oy_ + sizeY_ - 1, z1);
    (void)grid;
}

// kiloblocks InitRegions → UpdateSunRays(rx,rz): light one 16-column after load/gen.
// Pad ±16 so BFS crosses the chunk seam (no phantom wall). Sync — one column/frame
// matches ProcessStreaming budget; cheaper than world Init, correct unlike empty queue.
void LightMap::UpdateColumnSunRays(GridData& grid, int worldOx, int worldOz) {
    if (data_.empty() || sizeX_ <= 0) return;
    // Stream-in path (ProcessStreaming → TakeStreamedLightColumns).
    // Previous ±16 pad (48×Y×48) + PropagateBlock + re-MarkRegionDirty×5 was the
    // dominant chunk-boundary cost under continuous walking: every strip step paid
    // a near-Init sky BFS and forced a second mesh wave on the same neighbours
    // ProcessStreaming already marked. Outdoor columns light correctly from the
    // heightmap inside the 16×Y×16 window; edge cells then pull one step of sky
    // from already-lit resident neighbours without resetting those neighbours.
    const int cox = worldOx & ~15;
    const int coz = worldOz & ~15;
    int lx0 = cox - ox_;
    int lz0 = coz - oz_;
    int lx1 = lx0 + 16;
    int lz1 = lz0 + 16;
    if (lx0 < 0) lx0 = 0;
    if (lz0 < 0) lz0 = 0;
    if (lx1 > sizeX_) lx1 = sizeX_;
    if (lz1 > sizeZ_) lz1 = sizeZ_;
    if (lx0 >= lx1 || lz0 >= lz1) return;

    PropagateSky(grid, lx0, lx1, 0, sizeY_, lz0, lz1);

    // Seam seed: neighbour columns stay as-is (already lit). Raise rim cells of
    // the new column when a face-neighbour outside the window is brighter.
    static const int edx[4] = { -1, 1, 0, 0 };
    static const int edz[4] = { 0, 0, -1, 1 };
    for (int e = 0; e < 4; ++e) {
        for (int t = 0; t < 16; ++t) {
            int lx = lx0, lz = lz0;
            if (e == 0) { lx = lx0; lz = lz0 + t; }
            else if (e == 1) { lx = lx1 - 1; lz = lz0 + t; }
            else if (e == 2) { lx = lx0 + t; lz = lz0; }
            else { lx = lx0 + t; lz = lz1 - 1; }
            if (lx < lx0 || lx >= lx1 || lz < lz0 || lz >= lz1) continue;
            int nx = lx + edx[e], nz = lz + edz[e];
            if (nx < 0 || nz < 0 || nx >= sizeX_ || nz >= sizeZ_) continue;
            // outside the column window
            if (nx >= lx0 && nx < lx1 && nz >= lz0 && nz < lz1) continue;
            for (int ly = 0; ly < sizeY_; ++ly) {
                int wi = Index(lx + ox_, ly + oy_, lz + oz_);
                int ni = Index(nx + ox_, ly + oy_, nz + oz_);
                if (wi < 0 || ni < 0) continue;
                int nSky = LightPack::Sky(data_[(size_t)ni]);
                if (nSky <= 1) continue;
                int op = LightRules::OpacityAt(grid, lx + ox_, ly + oy_, lz + oz_);
                if (op >= 15) continue;
                int step = (op <= 0) ? 1 : op;
                int nl = LightPack::SaturateSub(nSky, step);
                int cur = LightPack::Sky(data_[(size_t)wi]);
                if (nl > cur) {
                    int blk = LightPack::Block(data_[(size_t)wi]);
                    data_[(size_t)wi] = LightPack::Make(nl, blk);
                }
            }
        }
    }
    // No PropagateBlock here — stream columns rarely need a full emitter BFS;
    // place/break still runs PropagateBlockLightsLocal. No MarkRegionDirty —
    // ProcessStreaming already MarkColumnAndNeighborsDirty before light runs;
    // re-marking forced a second mesh wave and amplified boundary stutter.
    (void)grid;
}

void LightMap::UpdateSunRays(GridData& grid) {
    RebuildHeightmap(grid);
    PropagateSky(grid, 0, sizeX_, 0, sizeY_, 0, sizeZ_);
}

void LightMap::UpdateSunRaysLocal(GridData& grid, int minX, int maxX, int minZ, int maxZ) {
    Enqueue(LightLayer::Sky, minX, oy_, minZ, maxX, oy_ + sizeY_ - 1, maxZ);
    (void)grid;
}

void LightMap::InvalidateSunRays(int, int) { dirty_ = true; }

void LightMap::AddLight(int x, int y, int z, uint16_t packed) {
    int i = Index(x, y, z);
    if (i < 0) return;
    int nb = LightPack::Block(packed);
    int sky = LightPack::Sky(data_[(size_t)i]);
    int cur = LightPack::Block(data_[(size_t)i]);
    if (nb > cur)
        data_[(size_t)i] = LightPack::Make(sky, nb);
}

uint16_t LightMap::GetLight(int x, int y, int z) const {
    int i = Index(x, y, z);
    if (i < 0) {
        // Outside the resident grid = outside the lit world volume.
        // Binary / kiloblocks: edge faces sample full sky (0x0f), NOT zero —
        // zero made every outward face on the world border pitch-black.
        return LightPack::Make(15, 0);
    }
    uint16_t v = data_[(size_t)i];
    return LightPack::Make(LightPack::Sky(v), LightPack::Block(v), LightPack::Mode(v));
}

uint16_t LightMap::GetFaceLight(int x, int y, int z, int face) const {
    // ourFace: 0=+X 1=-X 2=+Y 3=-Y 4=+Z 5=-Z (RegionMesher convention)
    int nx = x, ny = y, nz = z;
    uint16_t mode = LightPack::MODE_DEFAULT;
    switch (face) {
        case 0: nx++; mode = LightPack::MODE_DEFAULT; break;
        case 1: nx--; mode = LightPack::MODE_1800;    break;
        case 2: ny++; mode = LightPack::MODE_0800;    break;
        case 3: ny--; mode = LightPack::MODE_2000;    break;
        case 4: nz++; mode = LightPack::MODE_1000;    break;
        case 5: nz--; mode = LightPack::MODE_2800;    break;
        default: break;
    }
    // Face samples the neighbour cell in the face direction (kiloblocks
    // GetLight at AtXP/AtXN/…). Opaque solids store sky=0 / block=0 in their
    // own cell — correct for *culling* full cubes, but partial geometry still
    // draws that face:
    //   • BMT0 BH<16 slab top under a full block → NeedFaceYP always emits,
    //     neighbour is the solid → pure black top despite side-lit cell.
    //   • BMT1/2/4 cross/torch/cane use FaceColor(..., face=2) for the whole
    //     model → same pitch-black under any opaque above.
    // Take max(inside, outside) so a face drawn against an opaque neighbour
    // keeps the air/side light of its own cell (water path already preferred
    // inside then brighter outside). Exposed faces still pick the bright
    // outside air when it is higher.
    uint16_t outside = GetLight(nx, ny, nz);
    uint16_t inside  = GetLight(x, y, z);
    int sky = LightPack::Sky(outside);
    int blk = LightPack::Block(outside);
    int is = LightPack::Sky(inside);
    int ib = LightPack::Block(inside);
    if (is > sky) sky = is;
    if (ib > blk) blk = ib;
    return LightPack::Make(sky, blk, mode);
}

void LightMap::SetBrightness(float b) {
    if (b < 0.f) b = 0.f;
    if (b > 1.f) b = 1.f;
    brightness_ = b;
}

// =============================================================================
// Light colour LUT — kiloblocks / original Exploration Lite interpretation.
//
// BUG (fixed): previous LUT used max(sky, block) with an identical grey curve
// for both channels.  Daytime sky=15 then completely hid any L>0 emission
// outdoors; torch/lamp levels looked wrong even when the BFS nibble was correct.
//
// Correct model (GridDataLight.cpp / GridDataLightTables.inc):
//   • separate sRGB ramps for sun (5 day→night tables) and block light
//   • convert to linear, ADD sky + block, EncodeSRGB back
//   • L>0 is a block-channel contribution that adds on top of sky, not a
//     replacement via max()
// LUT is 16×16 = 256 entries, rebuilt only when brightness changes — zero
// per-vertex cost beyond the existing table lookup.
// =============================================================================
namespace {

constexpr float kLightTableBias = 0.5f;

// Default block-light sRGB colours (level 0..15), warm torch/lamp curve.
const uint32_t kDefaultBlockLights[16] = {
    0xff181818, 0xff1b1b1a, 0xff1f1e1d, 0xff252320, 0xff2c2925, 0xff34312c,
    0xff3f3b34, 0xff4c483f, 0xff5d584e, 0xff716c60, 0xff8b8578, 0xffaca598,
    0xffd5cec1, 0xfffffff6, 0xffffffff, 0xffffffff};

// Sun tables: [0] full day … [4] night (level 0..15).
const uint32_t kDefaultSunLights[5][16] = {
    {0xff000000, 0xff020202, 0xff050505, 0xff080808, 0xff0d0d0d, 0xff131313, 0xff1a1a1a,
     0xff232323, 0xff2e2e2e, 0xff3b3b3b, 0xff4d4d4d, 0xff626262, 0xff7e7e7e, 0xff9f9f9f,
     0xffcacaca, 0xffffffff},
    {0xff000000, 0xff010101, 0xff030304, 0xff060607, 0xff090a0a, 0xff0d0e0f, 0xff131315,
     0xff191a1c, 0xff212325, 0xff2b2d30, 0xff383a3e, 0xff484b50, 0xff5c5f66, 0xff747981,
     0xff9399a4, 0xffbac1cf},
    {0xff000000, 0xff010101, 0xff020203, 0xff040405, 0xff060708, 0xff090a0b, 0xff0d0e10,
     0xff111315, 0xff17191c, 0xff1e2025, 0xff262930, 0xff31353d, 0xff3f444e, 0xff505663,
     0xff656d7e, 0xff7f8a9f},
    {0xff000000, 0xff000001, 0xff010102, 0xff020303, 0xff040405, 0xff050608, 0xff08090b,
     0xff0a0c0f, 0xff0e1014, 0xff12151a, 0xff171b21, 0xff1e222b, 0xff262c37, 0xff313845,
     0xff3e4758, 0xff4e596f},
    {0xff000000, 0xff000000, 0xff000001, 0xff010102, 0xff020203, 0xff020304, 0xff030406,
     0xff050608, 0xff06080b, 0xff090b0e, 0xff0b0e13, 0xff0e1218, 0xff12171f, 0xff181d27,
     0xff1e2532, 0xff262f3f},
};

float SrgbToLinear(float v) {
    if (v <= 0.04045f) return v / 12.92f;
    return powf((v + 0.055f) / 1.055f, 2.4f);
}

float EncodeSRGB(float v) {
    if (v <= 0.0031308f) return v * 12.92f * 255.0f;
    return (powf(v, 0.41666666f) * 1.055f - 0.055f) * 255.0f;
}

void LoadLightTableRow(const uint32_t* colors, float* out16x3) {
    for (int i = 0; i < 16; ++i) {
        uint32_t c = colors[i];
        float rgb[3] = {
            (float)((c >> 16) & 0xff),
            (float)((c >> 8) & 0xff),
            (float)(c & 0xff)};
        for (int k = 0; k < 3; ++k) {
            float v = (rgb[k] + kLightTableBias) / 255.0f;
            out16x3[i * 3 + k] = SrgbToLinear(v);
        }
    }
}

} // namespace

void LightMap::UpdateLightMap() {
    // Skip rebuild only when brightness unchanged and table already valid.
    // tableDirty_ is a consumer signal (remesh), not a rebuild request.
    if (brightnessApplied_ >= 0.f && brightnessApplied_ == brightness_)
        return;
    brightnessApplied_ = brightness_;

    // Linear block ramp (static for process lifetime).
    static float blockLin[16 * 3];
    static float sunLin[5][16 * 3];
    static bool tablesReady = false;
    if (!tablesReady) {
        LoadLightTableRow(kDefaultBlockLights, blockLin);
        for (int t = 0; t < 5; ++t)
            LoadLightTableRow(kDefaultSunLights[t], sunLin[t]);
        tablesReady = true;
    }

    // brightness 1 → day (table 0), 0 → night (table 4). Same as kiloblocks SunTables
    // with sunLight = brightness_.
    float t = 1.f - brightness_;
    int i0 = 0, i1 = 0;
    float w0 = 1.f, w1 = 0.f;
    if (t >= 0.f) {
        i0 = i1 = 4;
        if (t <= 1.f) {
            t *= 4.f;
            i0 = (int)floorf(t);
            i1 = (int)ceilf(t);
            if (i0 < i1) {
                w1 = t - (float)i0;
                w0 = 1.f - w1;
            }
            if (i0 > 4) i0 = 4;
            if (i1 > 4) i1 = 4;
        }
    }

    for (int sky = 0; sky < 16; ++sky) {
        const float* s0 = &sunLin[i0][sky * 3];
        const float* s1 = &sunLin[i1][sky * 3];
        for (int block = 0; block < 16; ++block) {
            const float* b = &blockLin[block * 3];
            // ADDITIVE in linear space — this is the correct L>0 interpretation.
            float r = EncodeSRGB(w1 * s1[0] + w0 * s0[0] + b[0]);
            float g = EncodeSRGB(w1 * s1[1] + w0 * s0[1] + b[1]);
            float bl = EncodeSRGB(w1 * s1[2] + w0 * s0[2] + b[2]);
            auto pack8 = [](float v) -> uint32_t {
                if (v < 0.f) v = 0.f;
                if (v > 255.f) v = 255.f;
                return (uint32_t)(int)(v + 0.5f);
            };
            colorTable_[sky * 16 + block] =
                0xFF000000u | (pack8(r) << 16) | (pack8(g) << 8) | pack8(bl);
        }
    }
    tableDirty_ = true; // signal mesher / consumers that baked colours changed
}

uint32_t LightMap::GetLightColor(uint16_t packed) const {
    int sky = LightPack::Sky(packed);
    int block = LightPack::Block(packed);
    // Day/night is baked into colorTable_ via UpdateLightMap(brightness).
    // Block channel (L>0) is never dimmed by time-of-day — only sky is.
    // Cave residual: avoid pure black when both nibbles are 0.
    if (sky == 0 && block == 0)
        sky = 1;
    uint32_t uVar1 = colorTable_[(sky << 4) | block];
    // Face attenuation (kiloblocks GetLightColor scales; project face modes):
    //   +X 0x0000 → 0x9c, +Y 0x0800 → full, +Z 0x1000 → 0xd8
    //   -X 0x1800 → 199,  -Y 0x2000 → 0x94, -Z 0x2800 → 0xb3
    uint32_t mode = (uint32_t)(packed & LightPack::MODE_MASK);
    int scale;
    switch (mode) {
        case 0x0000: scale = 0x9c; break;
        case 0x0800: return uVar1;
        case 0x1000: scale = 0xd8; break;
        case 0x1800: scale = 199; break;
        case 0x2000: scale = 0x94; break;
        case 0x2800: scale = 0xb3; break;
        default: return uVar1;
    }
    uint32_t r = ((uVar1 >> 16) & 0xff) * scale >> 8;
    uint32_t g = ((uVar1 >> 8) & 0xff) * scale >> 8;
    uint32_t b = (uVar1 & 0xff) * scale >> 8;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}
