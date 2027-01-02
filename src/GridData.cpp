#include <cstdio>
#include <cstdint>
#include <vector>
#include "GridData.h"
#include "LZ4.h"
#include "StorageFile.h"
#include <sstream>
#include "Assets.h"
#include <cmath>
#include <cstring>
#include <algorithm>

GridData::GridData() {
    // Matching observed ctor defaults: LeavesQuality = 2, various zero-inits
    // Full field init (MeshBuffer, DDSFile, etc.) still being mapped.
}

GridData::~GridData() {}

void GridData::InitDimensionsFromWorldBounds() {
    // Logical bounds from scene / UI — do NOT allocate the full volume in RAM.
    // Resident window is always ≤ Far draw distance (192×128×192). Full world
    // lives on disk via EXP1 streaming (AllocateResident + SetView).
    originX = (int)worldMin.x;
    originY = (int)worldMin.y;
    originZ = (int)worldMin.z;
    biasX_ = 0;
    biasZ_ = 0;
    int fullX = (int)worldMax.x - originX;
    int fullY = (int)worldMax.y - originY;
    int fullZ = (int)worldMax.z - originZ;
    if (fullX < 1) fullX = 1;
    if (fullY < 1) fullY = 1;
    if (fullZ < 1) fullZ = 1;

    logicalMinX_ = originX;
    logicalMinY_ = originY;
    logicalMinZ_ = originZ;
    logicalMaxX_ = originX + fullX;
    logicalMaxY_ = originY + fullY;
    logicalMaxZ_ = originZ + fullZ;

    static const int kMaxResX = 192;
    static const int kMaxResY = 256;
    static const int kMaxResZ = 192;
    sizeX = fullX > kMaxResX ? kMaxResX : fullX;
    sizeY = fullY > kMaxResY ? kMaxResY : fullY;
    sizeZ = fullZ > kMaxResZ ? kMaxResZ : fullZ;
    // Align XZ to 16 (region grid)
    sizeX = (sizeX + 15) & ~15;
    sizeZ = (sizeZ + 15) & ~15;
    if (sizeX < 16) sizeX = 16;
    if (sizeY < 16) sizeY = 16;
    if (sizeZ < 16) sizeZ = 16;

    streamingWorld_ = (fullX > sizeX || fullZ > sizeZ);

    size_t n = (size_t)sizeX * (size_t)sizeY * (size_t)sizeZ;
    cellTypes.assign(n, 0);
    cellStates.assign(n, 0);
    aux4000L0_.assign((n >> 4) + 1, 0);
    aux4000L1_.assign((n >> 8) + 1, 0);
    aux4000L2_.assign((n >> 12) + 1, 0);
    aux4000L3_.assign((n >> 16) + 1, 0);
    InitRegions();
}

static inline int PosModGrid(int v, int m) {
    if (m <= 0) return 0;
    int r = v % m;
    if (r < 0) r += m;
    return r;
}

// -----------------------------------------------------------------------------
// Kiloblocks ring coordinate API (SetWindow + PosMod world → physical)
// -----------------------------------------------------------------------------

bool GridData::IsInResidentWindow(int wx, int wy, int wz) const {
    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0) return false;
    return wx >= originX && wx < originX + sizeX
        && wy >= originY && wy < originY + sizeY
        && wz >= originZ && wz < originZ + sizeZ;
}

bool GridData::WorldToLocal(int wx, int wy, int wz, int& lx, int& ly, int& lz) const {
    if (!IsInResidentWindow(wx, wy, wz)) return false;
    lx = wx - originX;
    ly = wy - originY;
    lz = wz - originZ;
    return true;
}

void GridData::SetWindow(int x0, int z0) {
    // kiloblocks GridData::SetWindow
    originX = x0;
    originZ = z0;
    if (sizeX > 0) {
        baseX_ = (x0 / sizeX) * sizeX;
        if (x0 % sizeX < 0) baseX_ -= sizeX;
        ringX0_ = PosModGrid(x0, sizeX);
        ringX1_ = PosModGrid(x0 + sizeX - 1, sizeX);
        biasX_ = ringX0_; // PosMod(origin, size) — LightMap + LocalToPhysical
    } else {
        baseX_ = ringX0_ = ringX1_ = biasX_ = 0;
    }
    if (sizeZ > 0) {
        baseZ_ = (z0 / sizeZ) * sizeZ;
        if (z0 % sizeZ < 0) baseZ_ -= sizeZ;
        ringZ0_ = PosModGrid(z0, sizeZ);
        ringZ1_ = PosModGrid(z0 + sizeZ - 1, sizeZ);
        biasZ_ = ringZ0_;
    } else {
        baseZ_ = ringZ0_ = ringZ1_ = biasZ_ = 0;
    }
    InitRowColLimits();
}

void GridData::SetRowLimits(int ringZ, int minX, int maxX) {
    if (ringZ < 0 || ringZ >= sizeZ || rowLimits_.size() < (size_t)sizeZ * 2) return;
    rowLimits_[(size_t)ringZ * 2] = (uint8_t)minX;
    rowLimits_[(size_t)ringZ * 2 + 1] = (uint8_t)maxX;
}

unsigned GridData::UpdateBorderVariables(int rx, int rz) {
    // kiloblocks GridData::UpdateBorderVariables — expand row/col limits when a
    // physical column is present so interior columns leave IsHidden edge state.
    // Returns neighbour flags: 1=+X, 8=-X, 4=+Z, 0x20=-Z (for light seam).
    const int rxCount = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    const int rzCount = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount) return 0;
    if (rowLimits_.size() < (size_t)sizeZ * 2 || colLimits_.size() < (size_t)sizeX * 2)
        return 0;

    const int x0 = rx * 16, z0 = rz * 16, x1 = x0 + 15, z1 = z0 + 15;
    const int rowMin = rowLimits_[(size_t)z0 * 2] == 0xff ? x0 : rowLimits_[(size_t)z0 * 2];
    const int rowMax = rowLimits_[(size_t)z0 * 2 + 1] == 0xff ? x1 : rowLimits_[(size_t)z0 * 2 + 1];
    const int colMin = colLimits_[(size_t)x0 * 2] == 0xff ? z0 : colLimits_[(size_t)x0 * 2];
    const int colMax = colLimits_[(size_t)x0 * 2 + 1] == 0xff ? z1 : colLimits_[(size_t)x0 * 2 + 1];

    int wRowMin = WorldXFromRing(rowMin), wRowMax = WorldXFromRing(rowMax);
    int wColMin = WorldZFromRing(colMin), wColMax = WorldZFromRing(colMax);
    unsigned flags = 0;
    if (wRowMin - 16 == WorldXFromRing(x0)) {
        flags = 1;
        wRowMin -= 16;
    } else if (wRowMax + 16 == WorldXFromRing(x1)) {
        wRowMax += 16;
        flags = 8;
    }
    if (wColMin - 16 == WorldZFromRing(z0)) {
        flags |= 4;
        wColMin = WorldZFromRing(z0);
    } else if (wColMax + 16 == WorldZFromRing(z1)) {
        flags |= 0x20;
        wColMax += 16;
    }
    const int newRowMin = PosModGrid(wRowMin, sizeX);
    const int newRowMax = PosModGrid(wRowMax, sizeX);
    const int newColMin = PosModGrid(wColMin, sizeZ);
    const int newColMax = PosModGrid(wColMax, sizeZ);
    for (int i = 0; i < 16; ++i) {
        SetRowLimits(z0 + i, newRowMin, newRowMax);
        if ((size_t)(x0 + i) * 2 + 1 < colLimits_.size()) {
            colLimits_[(size_t)(x0 + i) * 2] = (uint8_t)newColMin;
            colLimits_[(size_t)(x0 + i) * 2 + 1] = (uint8_t)newColMax;
        }
    }
    return flags;
}

void GridData::InitRowColLimits() {
    // Default after SetWindow: full ring span (kiloblocks Restore).
    // SetView overwrites with 0xff and expands via UpdateBorderVariables per column.
    if (sizeX <= 0 || sizeZ <= 0) {
        rowLimits_.clear();
        colLimits_.clear();
        return;
    }
    rowLimits_.assign((size_t)sizeZ * 2, 0xff);
    colLimits_.assign((size_t)sizeX * 2, 0xff);
    for (int z = 0; z < sizeZ; ++z) {
        rowLimits_[(size_t)z * 2] = (uint8_t)ringX0_;
        rowLimits_[(size_t)z * 2 + 1] = (uint8_t)ringX1_;
    }
    for (int x = 0; x < sizeX; ++x) {
        colLimits_[(size_t)x * 2] = (uint8_t)ringZ0_;
        colLimits_[(size_t)x * 2 + 1] = (uint8_t)ringZ1_;
    }
}

bool GridData::IsHiddenPhysical(int rx, int rz) const {
    // kiloblocks GridData::IsHidden — edge limits + drawDistance from view
    const int rxCount = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    const int rzCount = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount) return true;
    if (columns_.empty()) return true;
    const ChunkColumn& c = ColumnAt(rx, rz);
    if (c.worldX == 0x7fffffff || c.pending) return true;

    const int x0 = rx * 16, z0 = rz * 16;
    if (!rowLimits_.empty() && !colLimits_.empty() &&
        (size_t)z0 * 2 + 1 < rowLimits_.size() &&
        (size_t)x0 * 2 + 1 < colLimits_.size()) {
        const int rowMin = rowLimits_[(size_t)z0 * 2];
        const int rowMax = rowLimits_[(size_t)z0 * 2 + 1];
        const int colMin = colLimits_[(size_t)x0 * 2];
        const int colMax = colLimits_[(size_t)x0 * 2 + 1];
        if (rowMin == 0xff || rowMax == 0xff || colMin == 0xff || colMax == 0xff)
            return true;
        // Outer rim of resident window is hidden unless window sits on logical
        // world edge (kiloblocks winX0_==worldMinX_ exception). UpdateBorderVariables
        // expands limits so interior columns leave the "min==x0" / "max==x0+15" case.
        const int worldMinX = logicalMinX_;
        const int worldMaxX = logicalMaxX_;
        const int worldMinZ = logicalMinZ_;
        const int worldMaxZ = logicalMaxZ_;
        if (rowMin == x0 && !(ringX0_ == x0 && originX == worldMinX)) return true;
        if (rowMax == x0 + 15 && !(ringX1_ == x0 + 15 && originX + sizeX == worldMaxX)) return true;
        if (colMin == z0 && !(ringZ0_ == z0 && originZ == worldMinZ)) return true;
        if (colMax == z0 + 15 && !(ringZ1_ == z0 + 15 && originZ + sizeZ == worldMaxZ)) return true;
    }

    if (viewX_ == 0x7fffffff || viewZ_ == 0x7fffffff) return false;
    const int dd = drawDistance_ > 0 ? drawDistance_ : viewDistanceCells_;
    // Clamp view against logical world (kiloblocks)
    int vx = viewX_, vz = viewZ_;
    if (logicalMaxX_ > logicalMinX_) {
        if (vx < logicalMinX_) vx = logicalMinX_;
        if (vx > logicalMaxX_) vx = logicalMaxX_;
    }
    if (logicalMaxZ_ > logicalMinZ_) {
        if (vz < logicalMinZ_) vz = logicalMinZ_;
        if (vz > logicalMaxZ_) vz = logicalMaxZ_;
    }
    if (std::abs(vx - c.worldX - 8) >= dd) return true;
    if (dd <= std::abs(vz - c.worldZ - 8)) return true;
    return false;
}

bool GridData::IsColumnHidden(int rx, int rz) const {
    return IsHiddenPhysical(rx, rz);
}

bool GridData::IsColumnHiddenWorld(int worldX, int worldZ) const {
    int ox = worldX & ~15, oz = worldZ & ~15;
    if (sizeX <= 0 || sizeZ <= 0) return true;
    if (ox < originX || ox >= originX + sizeX || oz < originZ || oz >= originZ + sizeZ)
        return true;
    return IsHiddenPhysical(WorldToColumnRx(ox), WorldToColumnRz(oz));
}

uint8_t GridData::GetColumnHidden(int rx, int rz) const {
    const int rxCount = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    const int rzCount = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount || columns_.empty())
        return 1;
    return ColumnAt(rx, rz).hidden;
}

void GridData::ProcessColumnVisibility(float dirX, float dirZ) {
    // kiloblocks ProcessChunk show half: drain queue then scan window for hide/show
    if (sizeX < 16 || sizeZ < 16) return;
    const int rxCount = (sizeX + 15) / 16;
    const int rzCount = (sizeZ + 15) / 16;

    if (showHead_ < showQueue_.size()) {
        while (showHead_ < showQueue_.size()) {
            const auto p = showQueue_[showHead_++];
            if (p.first < 0 || p.second < 0 || p.first >= rxCount || p.second >= rzCount)
                continue;
            ChunkColumn& c = ColumnAt(p.first, p.second);
            if (c.hidden == 2) {
                c.hidden = 0;
                if (c.worldX != 0x7fffffff)
                    MarkRegionDirty(c.worldX, 0, c.worldZ);
                break; // one reveal per call
            }
        }
        if (showHead_ >= showQueue_.size()) {
            showQueue_.clear();
            showHead_ = 0;
        }
        return; // kiloblocks: show drain exclusive with pending load same tick
    }

    int startX = originX, stepX = 16;
    if (!(dirX >= 0.f)) {
        stepX = -16;
        startX = originX + sizeX - 16;
    }
    int startZ = originZ, stepZ = 16;
    if (!(dirZ >= 0.f)) {
        stepZ = -16;
        startZ = originZ + sizeZ - 16;
    }
    int wz = startZ;
    for (int j = 0; j < rzCount; ++j, wz += stepZ) {
        int wx = startX;
        for (int i = 0; i < rxCount; ++i, wx += stepX) {
            const int rx = WorldToColumnRx(wx);
            const int rz = WorldToColumnRz(wz);
            ChunkColumn& c = ColumnAt(rx, rz);
            if (c.pending || c.worldX == 0x7fffffff) continue;
            if (!IsHiddenPhysical(rx, rz)) {
                if (c.hidden == 1) {
                    c.hidden = 2;
                    showQueue_.push_back({rx, rz});
                }
            } else {
                c.hidden = 1;
            }
        }
    }
}

int GridData::WorldXFromRing(int px) const {
    // kiloblocks WorldX: (x < ringX0 ? sx : 0) + x + baseX
    if (sizeX <= 0) return px;
    return (px < ringX0_ ? sizeX : 0) + px + baseX_;
}

int GridData::WorldZFromRing(int pz) const {
    if (sizeZ <= 0) return pz;
    return (pz < ringZ0_ ? sizeZ : 0) + pz + baseZ_;
}

int GridData::WorldToColumnRx(int worldX) const {
    if (sizeX <= 0) return 0;
    return PosModGrid(worldX, sizeX) >> 4;
}

int GridData::WorldToColumnRz(int worldZ) const {
    if (sizeZ <= 0) return 0;
    return PosModGrid(worldZ, sizeZ) >> 4;
}

int GridData::LocalToPhysicalIndex(int lx, int ly, int lz) const {
    // local (window-relative) → world → pure PosMod physical
    if (lx < 0 || ly < 0 || lz < 0 || lx >= sizeX || ly >= sizeY || lz >= sizeZ)
        return -1;
    const int wx = originX + lx;
    const int wz = originZ + lz;
    const int px = PosModGrid(wx, sizeX);
    const int pz = PosModGrid(wz, sizeZ);
    return px + sizeX * (ly + sizeY * pz);
}

bool GridData::WorldToCell(int wx, int wy, int wz, int& px, int& py, int& pz) const {
    // kiloblocks: x = PosMod(wx,sx), y = wy (window Y), z = PosMod(wz,sz)
    if (!IsInResidentWindow(wx, wy, wz)) return false;
    px = PosModGrid(wx, sizeX);
    py = wy - originY;
    pz = PosModGrid(wz, sizeZ);
    return true;
}

bool GridData::WorldToCell(int wx, int wy, int wz, int& px, int& py, int& pz, int& flatIndex) const {
    if (!WorldToCell(wx, wy, wz, px, py, pz)) return false;
    flatIndex = px + sizeX * (py + sizeY * pz);
    return true;
}

void GridData::CellToWorld(int flatIndex, int& wx, int& wy, int& wz) const {
    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0) {
        wx = wy = wz = 0;
        return;
    }
    int px = flatIndex % sizeX;
    int t = flatIndex / sizeX;
    int py = t % sizeY;
    int pz = t / sizeY;
    wx = WorldXFromRing(px);
    wy = py + originY;
    wz = WorldZFromRing(pz);
}

int GridData::CoordToIndex(int x, int y, int z) const {
    int px, py, pz, flat;
    if (!WorldToCell(x, y, z, px, py, pz, flat)) return -1;
    return flat;
}

void GridData::IndexToWorld(int cellIndex, int& x, int& y, int& z) const {
    CellToWorld(cellIndex, x, y, z);
}

static void IndexToWorldImpl(const GridData& g, int cellIndex, int& x, int& y, int& z) {
    g.CellToWorld(cellIndex, x, y, z);
}

void GridData::EnsureColumnsSize() {
    const int rxCount = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    const int rzCount = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    const size_t n = (size_t)rxCount * (size_t)rzCount;
    if (columns_.size() != n) {
        columns_.assign(n, ChunkColumn());
        StampColumnWorldCoords();
    }
}

void GridData::StampColumnWorldCoords() {
    // columns_ indexed by PHYSICAL ring slot (PosMod(world,size)>>4), not window order.
    const int rxCount = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    const int rzCount = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    if (columns_.size() != (size_t)rxCount * (size_t)rzCount)
        columns_.assign((size_t)rxCount * (size_t)rzCount, ChunkColumn());
    else {
        for (size_t i = 0; i < columns_.size(); ++i) {
            columns_[i].worldX = 0x7fffffff;
            columns_[i].worldZ = 0x7fffffff;
            columns_[i].pending = false;
            // modified left so overlap can be remapped by caller
        }
    }
    for (int wz = originZ; wz < originZ + sizeZ; wz += 16) {
        for (int wx = originX; wx < originX + sizeX; wx += 16) {
            const int rx = WorldToColumnRx(wx);
            const int rz = WorldToColumnRz(wz);
            ChunkColumn& c = columns_[(size_t)rx + (size_t)rz * (size_t)rxCount];
            c.worldX = wx;
            c.worldZ = wz;
        }
    }
}

GridData::ChunkColumn& GridData::ColumnAt(int rx, int rz) {
    EnsureColumnsSize();
    const int rxCount = (sizeX + 15) / 16;
    return columns_[(size_t)rx + (size_t)rz * (size_t)rxCount];
}

const GridData::ChunkColumn& GridData::ColumnAt(int rx, int rz) const {
    static const ChunkColumn kEmpty;
    const int rxCount = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    const int rzCount = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount) return kEmpty;
    if (columns_.size() != (size_t)rxCount * (size_t)rzCount) return kEmpty;
    return columns_[(size_t)rx + (size_t)rz * (size_t)rxCount];
}

void GridData::MarkColumnModified(int rx, int rz) {
    EnsureColumnsSize();
    const int rxCount = (sizeX + 15) / 16;
    const int rzCount = (sizeZ + 15) / 16;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount) return;
    columns_[(size_t)rx + (size_t)rz * (size_t)rxCount].modified = true;
}

bool GridData::IsColumnModified(int rx, int rz) const {
    const int rxCount = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    const int rzCount = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount) return true;
    if (columns_.size() != (size_t)rxCount * (size_t)rzCount) return true;
    return columns_[(size_t)rx + (size_t)rz * (size_t)rxCount].modified;
}

void GridData::ClearColumnModified(int rx, int rz) {
    EnsureColumnsSize();
    const int rxCount = (sizeX + 15) / 16;
    const int rzCount = (sizeZ + 15) / 16;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount) return;
    columns_[(size_t)rx + (size_t)rz * (size_t)rxCount].modified = false;
}

void GridData::SetColumnPending(int rx, int rz, bool pending) {
    EnsureColumnsSize();
    const int rxCount = (sizeX + 15) / 16;
    const int rzCount = (sizeZ + 15) / 16;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount) return;
    columns_[(size_t)rx + (size_t)rz * (size_t)rxCount].pending = pending;
}

bool GridData::IsColumnPending(int rx, int rz) const {
    const int rxCount = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    const int rzCount = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    if (rx < 0 || rz < 0 || rx >= rxCount || rz >= rzCount) return false;
    if (columns_.size() != (size_t)rxCount * (size_t)rzCount) return false;
    return columns_[(size_t)rx + (size_t)rz * (size_t)rxCount].pending;
}

int GridData::ColumnWorldX(int rx, int rz) const {
    const ChunkColumn& c = ColumnAt(rx, rz);
    if (c.worldX != 0x7fffffff) return c.worldX;
    // Physical ring slot → world via SetWindow inverse
    return WorldXFromRing(rx * 16);
}

int GridData::ColumnWorldZ(int rx, int rz) const {
    const ChunkColumn& c = ColumnAt(rx, rz);
    if (c.worldZ != 0x7fffffff) return c.worldZ;
    return WorldZFromRing(rz * 16);
}

void GridData::ClearColumnCells(int rx, int rz) {
    // rx,rz are PHYSICAL ring column indices (PosMod(world,size)>>4).
    // Cells at px=rx*16..+15, pz=rz*16..+15 are contiguous in X within the column.
    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0) return;
    const int px0 = rx * 16, pz0 = rz * 16;
    if (px0 < 0 || pz0 < 0 || px0 + 16 > sizeX || pz0 + 16 > sizeZ) return;
    for (int lz = 0; lz < 16; ++lz) {
        const int pz = pz0 + lz;
        for (int ly = 0; ly < sizeY; ++ly) {
            const size_t base = (size_t)px0 + (size_t)sizeX * ((size_t)ly + (size_t)sizeY * (size_t)pz);
            if (base + 16 <= cellTypes.size()) {
                std::memset(cellTypes.data() + base, 0, 16);
                std::memset(cellStates.data() + base, 0, 16 * sizeof(unsigned short));
            }
        }
    }
}

// ---------------------------------------------------------------------------
// SetState (0x77380, 617 B) — recovered algorithm
//
// Verified control flow from pdf:
//   combined = (cellStates[idx] & 0x4000) | (newState & 0xBFFF)
//   Write combined into aux map at +0x230 (word per cell)
//   If bit 0x4000 of newState differs from aux at +0x258:
//     hierarchical byte-count maps updated at shifts >>4, >>8, >>12, >>16
//     maps at +0x278, +0x270, +0x268, +0x260 (and symmetric path at +0x250..)
//     each level: count += (new?1:0) - (old?1:0); propagate if 0↔nonzero
//   Write newState into aux at +0x258
//
// Primary cellStates@+0x78 is also written by SetCell; SetState focuses on
// the parallel aux structures and hierarchical occupancy of bit 0x4000.
// ---------------------------------------------------------------------------
void GridData::UpdateHierarchy4000(int cellIndex, bool bitOn) {
    // Hierarchical occupancy for STATE_BIT_4000.
    // Original uses separate byte arrays per shift level; we keep parallel
    // count arrays sized to the grid (simplified layout, same semantics).
    if (aux4000L0_.empty()) return;
    auto bump = [](std::vector<uint8_t>& arr, int i, int delta) -> bool {
        if (i < 0 || (size_t)i >= arr.size()) return false;
        int v = (int)arr[i] + delta;
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        bool was = arr[i] != 0;
        arr[i] = (uint8_t)v;
        bool now = arr[i] != 0;
        return was != now; // true if occupancy toggled → propagate
    };
    int i4  = cellIndex >> 4;
    int i8  = cellIndex >> 8;
    int i12 = cellIndex >> 12;
    int i16 = cellIndex >> 16;
    int d = bitOn ? 1 : -1;
    if (!bump(aux4000L0_, i4, d)) return;
    if (!bump(aux4000L1_, i8, d)) return;
    if (!bump(aux4000L2_, i12, d)) return;
    bump(aux4000L3_, i16, d);
}

void GridData::SetState(int cellIndex, unsigned short newState) {
    if (cellIndex < 0 || (size_t)cellIndex >= cellStates.size()) return;

    unsigned short oldStored = cellStates[cellIndex];
    // Binary: aux230 gets (old & 0x4000) | (new & 0xBFFF)
    //         aux258 gets full newState
    //         hierarchical counts track newState's 0x4000 bit
    // Primary cellStates: store full newState so callers can set/clear 0x4000.
    bool oldBit = (oldStored & STATE_BIT_4000) != 0;
    bool newBit = (newState & STATE_BIT_4000) != 0;
    if (oldBit != newBit) {
        UpdateHierarchy4000(cellIndex, newBit);
        // Same-tick cascade: Spread/feed that raises 0x4000 during UpdateWater
        // must be processed in this deadline (kiloblocks FlushStateBuffer path).
        // Without this, each hop waits a full waterPeriod_ → visible "think" lag.
        if (newBit && waterUpdateActive_)
            waterWakeQueue_.push_back(cellIndex);
    }

    cellStates[cellIndex] = newState;
}

// ---------------------------------------------------------------------------
// SetCell (0x77d80, 5910 B / 122 BBs) — see
//   pseudocode/recovered/0x77d80_SetCell_COMPLETE.md
//
// Side-effect order (CONFIRMED §5):
//   type write → dirty maps → region+0x1f → aux/hierarchy → neighbour region dirty
//   → neighbour SetState |0xC000 gated by this+0xf0 + bounds
// Region array is XZ-only (stride 0xa4); Y is inside the column, not a key.
// ---------------------------------------------------------------------------
void GridData::SetCell(int x, int y, int z, unsigned char type, unsigned short state) {
    int idx = CoordToIndex(x, y, z);
    if (idx < 0) return;

    unsigned char oldType = cellTypes[idx];
    unsigned short oldState = cellStates[idx];
    bool typeChanged = (oldType != type);

    cellTypes[idx] = type;
    SetState(idx, state);
    unsigned short newState = cellStates[idx];

    bool bit2000Changed = ((oldState ^ newState) & STATE_BIT_2000) != 0;
    bool bit3c0Changed  = ((oldState ^ newState) & STATE_BIT_3C0) != 0;
    bool levelChanged   = ((oldState ^ newState) & STATE_LEVEL_MASK) != 0;
    // Geometry-bearing state: open/facing/upper/attach (low 4 bits + bit3),
    // door/gate/trapdoor/stairs/lamp/torch orientation. Exclude hierarchy 0x4000/0x8000.
    bool geomStateChanged = ((oldState ^ newState) & 0x3C0F) != 0;
    // 0x4000 is hierarchy scheduling only — geometry uses type / fluid bits / level / orient.
    bool meshRelevant = typeChanged || bit2000Changed || bit3c0Changed || levelChanged || geomStateChanged;

    if (meshRelevant) {
        // region[rx,rz] + 0x1f = 1  (XZ column)
        MarkRegionDirty(x, y, z);
        meshesDirty_ = true;
        // Track EXP1 column dirty so SetView can skip saves for untouched strips
        if (streamingWorld_ && sizeX > 0 && IsInResidentWindow(x, y, z)) {
            MarkColumnModified(WorldToColumnRx(x), WorldToColumnRz(z));
        }

        // Neighbour region dirty only on X/Z faces of the 16-column (binary XZ regions).
        // Y is vertical inside the same column — no separate region key.
        if (typeChanged || bit2000Changed || bit3c0Changed) {
            int lx = x & 15, lz = z & 15;
            if (lx == 0)  MarkRegionDirty(x - 1, y, z);
            if (lx == 15) MarkRegionDirty(x + 1, y, z);
            if (lz == 0)  MarkRegionDirty(x, y, z - 1);
            if (lz == 15) MarkRegionDirty(x, y, z + 1);
        }

        // Light dirty once at edit. Torch radius 15; plain solid/sky only ±1 column.
        // bit3c0Changed: lava appear/disappear must re-emit (world lava is type 0 + state).
        if (typeChanged || bit2000Changed || bit3c0Changed) {
            int emit = 0;
            if (const Material* m = GetMaterial((int)type)) {
                int L = (int)(int8_t)m->sizeL();
                if (L > 0) emit = L;
            }
            if (oldType) {
                if (const Material* m = GetMaterial((int)oldType)) {
                    int L = (int)(int8_t)m->sizeL();
                    if (L > 0) emit = L > emit ? L : emit;
                }
            }
            // kiloblocks: lava state → block light 15
            if (IsLavaFluidState(newState) || IsLavaFluidState(oldState))
                emit = 15;
            // Mesh remesh for lit columns happens after light prop marks dirty.
            // Use actual emission L as radius (torch ~14), not hard-coded 15 —
            // PropagateBlockLightsLocal sizes the block box from this AABB.
            // Radius 2 for non-emitters (solid sky/occlusion neighbourhood).
            NoteLightDirty(x, y, z, emit > 0 ? emit : 2);
        }
    }

    // Neighbour SetState | 0xC000 — gated by this+0xf0 (batchFlag_).
    // Binary full-path / state-only reentry when (old^new)&0x3fff != 0 (not 0x4000 alone).
    // Material predicates PARTIAL — bounds only (Y- requires y>originY).
    // SetState does NOT mark region dirty — mesh dirty is region+0x1f only.
    bool lowBitsChanged = ((oldState ^ newState) & 0x3fff) != 0;
    if (batchFlag_ == 0 && (typeChanged || lowBitsChanged)) {
        auto orNeighbour = [&](int nx, int ny, int nz) {
            int nidx = CoordToIndex(nx, ny, nz);
            if (nidx < 0) return;
            unsigned short ns = cellStates[nidx];
            unsigned short merged = (unsigned short)(ns | 0xC000);
            if (merged != ns)
                SetState(nidx, merged);
        };
        orNeighbour(x - 1, y, z);
        orNeighbour(x + 1, y, z);
        if (y > originY)
            orNeighbour(x, y - 1, z);
        orNeighbour(x, y + 1, z);
        orNeighbour(x, y, z - 1);
        orNeighbour(x, y, z + 1);
    }
}

// ---------------------------------------------------------------------------
// Region array (binary +0x80, stride 0xa4) — XZ index only
// ---------------------------------------------------------------------------
void GridData::InitRegions() {
    // Physical ring slots: one Region per PosMod column (same layout as columns_).
    regionCountX_ = sizeX > 0 ? (sizeX + 15) / 16 : 0;
    regionCountZ_ = sizeZ > 0 ? (sizeZ + 15) / 16 : 0;
    if (regionCountX_ < 1) regionCountX_ = 1;
    if (regionCountZ_ < 1) regionCountZ_ = 1;
    // Debug only: window min as "origin" of linear dump tools
    regionOriginRx_ = (originX & ~15) >> 4;
    regionOriginRz_ = (originZ & ~15) >> 4;
    regions_.assign((size_t)regionCountX_ * (size_t)regionCountZ_, Region{});
    // Stamp world identity from current window via pure PosMod slots
    for (int wz = originZ; wz < originZ + sizeZ; wz += 16) {
        for (int wx = originX; wx < originX + sizeX; wx += 16) {
            const int prx = WorldToColumnRx(wx);
            const int prz = WorldToColumnRz(wz);
            Region& r = regions_[(size_t)prz * (size_t)regionCountX_ + (size_t)prx];
            r.Init(wx, 0, wz);
            r.active() = 1;
            r.dirty() = 0;
        }
    }
    dirtyRegionIndices_.clear();
    dirtyRegions_.clear();
    waterDeadline_ = 0;
    waterLongDeadline_ = 0;
    waterClockMs_ = 0;
}

GridData::Region* GridData::GetRegionByIndex(int prx, int prz) {
    // prx/prz = physical ring column indices [0, regionCount)
    if (prx < 0 || prz < 0 || prx >= regionCountX_ || prz >= regionCountZ_)
        return nullptr;
    return &regions_[(size_t)prz * (size_t)regionCountX_ + (size_t)prx];
}

GridData::Region* GridData::GetRegionByWorld(int worldX, int worldZ) {
    int ox = worldX & ~15;
    int oz = worldZ & ~15;
    // Outside resident window → no region (same as cells)
    if (sizeX <= 0 || sizeZ <= 0) return nullptr;
    if (ox < originX || ox >= originX + sizeX || oz < originZ || oz >= originZ + sizeZ)
        return nullptr;
    return GetRegionByIndex(WorldToColumnRx(ox), WorldToColumnRz(oz));
}

const GridData::Region* GridData::GetRegionByWorld(int worldX, int worldZ) const {
    int ox = worldX & ~15;
    int oz = worldZ & ~15;
    if (sizeX <= 0 || sizeZ <= 0) return nullptr;
    if (ox < originX || ox >= originX + sizeX || oz < originZ || oz >= originZ + sizeZ)
        return nullptr;
    int prx = WorldToColumnRx(ox);
    int prz = WorldToColumnRz(oz);
    if (prx < 0 || prz < 0 || prx >= regionCountX_ || prz >= regionCountZ_)
        return nullptr;
    return &regions_[(size_t)prz * (size_t)regionCountX_ + (size_t)prx];
}

void GridData::MarkRegionDirty(int x, int /*y*/, int z) {
    // Dirty the physical ring slot that currently owns this world column.
    int ox = x & ~15;
    int oz = z & ~15;
    if (sizeX <= 0 || sizeZ <= 0) return;
    if (ox < originX || ox >= originX + sizeX || oz < originZ || oz >= originZ + sizeZ)
        return;
    int prx = WorldToColumnRx(ox);
    int prz = WorldToColumnRz(oz);
    if (prx < 0 || prz < 0 || prx >= regionCountX_ || prz >= regionCountZ_)
        return;
    int flat = prz * regionCountX_ + prx;
    Region& r = regions_[(size_t)flat];
    // Keep region world identity in sync (enter/leave may have restamped columns)
    if (r.x != ox || r.z != oz) {
        r.x = ox;
        r.z = oz;
    }
    if (r.dirty() != 0) return; // already on sparse list
    r.dirty() = 1;
    r.active() = 1;
    dirtyRegionIndices_.push_back(flat);
}

bool GridData::IsRegionDirtyWorld(int worldX, int worldZ) const {
    const Region* r = GetRegionByWorld(worldX, worldZ);
    return r && r->dirty() != 0;
}

int GridData::CollectDirtyRegions(int* outOx, int* outOz, int maxOut) const {
    if (!outOx || !outOz || maxOut <= 0) return 0;
    int n = 0;
    for (size_t i = 0; i < dirtyRegionIndices_.size() && n < maxOut; ++i) {
        int flat = dirtyRegionIndices_[i];
        if (flat < 0 || (size_t)flat >= regions_.size()) continue;
        const Region& r = regions_[(size_t)flat];
        if (r.dirty() == 0) continue;
        outOx[n] = r.x & ~15;
        outOz[n] = r.z & ~15;
        ++n;
    }
    return n;
}

void GridData::NoteLightDirty(int x, int y, int z, int radius) {
    const int R = radius > 0 ? radius : 2;
    int x0 = x - R, y0 = y - R, z0 = z - R;
    int x1 = x + R + 1, y1 = y + R + 1, z1 = z + R + 1;
    if (!lightDirty_) {
        lightDirty_ = true;
        lightDirtyMinX_ = x0; lightDirtyMinY_ = y0; lightDirtyMinZ_ = z0;
        lightDirtyMaxX_ = x1; lightDirtyMaxY_ = y1; lightDirtyMaxZ_ = z1;
    } else {
        if (x0 < lightDirtyMinX_) lightDirtyMinX_ = x0;
        if (y0 < lightDirtyMinY_) lightDirtyMinY_ = y0;
        if (z0 < lightDirtyMinZ_) lightDirtyMinZ_ = z0;
        if (x1 > lightDirtyMaxX_) lightDirtyMaxX_ = x1;
        if (y1 > lightDirtyMaxY_) lightDirtyMaxY_ = y1;
        if (z1 > lightDirtyMaxZ_) lightDirtyMaxZ_ = z1;
    }
}

bool GridData::ConsumeLightDirty() {
    bool d = lightDirty_;
    lightDirty_ = false;
    return d;
}

bool GridData::GetLightDirtyAABB(int& minX, int& minY, int& minZ,
                                 int& maxX, int& maxY, int& maxZ) const {
    // Valid after ConsumeLightDirty only if we snapshot first — caller should
    // read AABB before Consume, or we keep last AABB. Keep last bounds always.
    minX = lightDirtyMinX_; minY = lightDirtyMinY_; minZ = lightDirtyMinZ_;
    maxX = lightDirtyMaxX_; maxY = lightDirtyMaxY_; maxZ = lightDirtyMaxZ_;
    return maxX > minX && maxY > minY && maxZ > minZ;
}

void GridData::ClearRegionDirtyAt(int worldOx, int worldOz) {
    int ox = worldOx & ~15;
    int oz = worldOz & ~15;
    if (sizeX <= 0 || sizeZ <= 0) return;
    if (ox < originX || ox >= originX + sizeX || oz < originZ || oz >= originZ + sizeZ)
        return;
    int prx = WorldToColumnRx(ox);
    int prz = WorldToColumnRz(oz);
    if (prx < 0 || prz < 0 || prx >= regionCountX_ || prz >= regionCountZ_)
        return;
    int flat = prz * regionCountX_ + prx;
    regions_[(size_t)flat].dirty() = 0;
    for (size_t i = 0; i < dirtyRegionIndices_.size(); ) {
        if (dirtyRegionIndices_[i] == flat) {
            dirtyRegionIndices_[i] = dirtyRegionIndices_.back();
            dirtyRegionIndices_.pop_back();
        } else {
            ++i;
        }
    }
}

void GridData::ClearAllRegionDirty() {
    for (int flat : dirtyRegionIndices_) {
        if (flat >= 0 && (size_t)flat < regions_.size())
            regions_[(size_t)flat].dirty() = 0;
    }
    dirtyRegionIndices_.clear();
    dirtyRegions_.clear();
}

void GridData::SyncHierarchyFromStates() {
    // After bulk PutCell / FillCells the primary states may carry 0x4000 while
    // hierarchy maps are zero. Rebuild counts from cellStates so UpdateWater
    // sees gen-time liquid sources (0xE000 / 0xC3C0).
    if (cellStates.empty()) return;
    std::fill(aux4000L0_.begin(), aux4000L0_.end(), 0);
    std::fill(aux4000L1_.begin(), aux4000L1_.end(), 0);
    std::fill(aux4000L2_.begin(), aux4000L2_.end(), 0);
    std::fill(aux4000L3_.begin(), aux4000L3_.end(), 0);
    const size_t n = cellStates.size();
    for (size_t i = 0; i < n; ++i) {
        if (cellStates[i] & STATE_BIT_4000)
            UpdateHierarchy4000((int)i, true);
    }
}

// ---------------------------------------------------------------------------
// FillCells (0x79ac0, 339 B) — CONFIRMED pure bulk fill
//
// Signature: FillCells(x0,y0,z0, x1,y1,z1, type, state)
// Bounds are exclusive: dx=x1-x0, dy=y1-y0, dz=z1-z0; zero-trip if <=0.
// Triple nested loop (Z outer, then Y, then X) writes:
//   types[index]  = type   (uint8)
//   states[index] = state  (uint16)
// Strides: sizeX@+0x44, sizeXZ@+0x50. No SetCell, no dirty, no hierarchy,
// no light/water side effects. is-pure: true.
// ---------------------------------------------------------------------------
void GridData::FillCells(int x0, int y0, int z0, int x1, int y1, int z1, unsigned char type) {
    FillCells(x0, y0, z0, x1, y1, z1, type, static_cast<unsigned short>(0));
}

void GridData::FillCells(int x0, int y0, int z0, int x1, int y1, int z1,
                         unsigned char type, unsigned short state) {
    // Exclusive extents matching binary (sub + jle zero-trip).
    int dx = x1 - x0;
    int dy = y1 - y0;
    int dz = z1 - z0;
    if (dx <= 0 || dy <= 0 || dz <= 0)
        return;
    if (cellTypes.empty() || cellStates.empty())
        return;

    // Linear index base = x0 + sizeX*y0 + sizeXZ*z0
    // sizeX = sizeX_, sizeXZ = sizeX_*sizeY_ (mirrored from this+0x44 / +0x50)
    for (int iz = 0; iz < dz; ++iz) {
        int z = z0 + iz;
        for (int iy = 0; iy < dy; ++iy) {
            int y = y0 + iy;
            for (int ix = 0; ix < dx; ++ix) {
                int x = x0 + ix;
                int idx = CoordToIndex(x, y, z);
                if (idx < 0) continue;
                cellTypes[idx]  = type;
                cellStates[idx] = state;
            }
        }
    }
}

void GridData::FillState(int x0, int y0, int z0, int x1, int y1, int z1, unsigned short state) {
    // Pure state fill (no type change, no SetCell side effects).
    int dx = x1 - x0;
    int dy = y1 - y0;
    int dz = z1 - z0;
    if (dx <= 0 || dy <= 0 || dz <= 0) return;
    for (int iz = 0; iz < dz; ++iz) {
        int z = z0 + iz;
        for (int iy = 0; iy < dy; ++iy) {
            int y = y0 + iy;
            for (int ix = 0; ix < dx; ++ix) {
                int x = x0 + ix;
                int idx = CoordToIndex(x, y, z);
                if (idx >= 0) cellStates[idx] = state;
            }
        }
    }
}

bool GridData::IsUnderwater(const Vector& pos) const {
    // Binary IsUnderwater @ 0x7b350: fluid bits (state & 0x3fc0), then
    // GetWaterBlockFaceYP + triangle test — sample must be under the liquid
    // surface, not merely inside a water-typed cell. Shallow level-7 puddles
    // (height 1/16) therefore do not force Swim when the body sample is above
    // the free surface.
    int bx = (int)std::floor(pos.x);
    int by = (int)std::floor(pos.y);
    int bz = (int)std::floor(pos.z);
    int idx = CoordToIndex(bx, by, bz);
    if (idx < 0) return false;
    // Binary: fluid = (state & 0x3fc0) != 0. World liquid is type 0 + state;
    // material id 5 is not a world liquid carrier (blocks.txt S-Index hidden).
    bool fluid = (idx < (int)cellStates.size() && (cellStates[idx] & 0x3fc0) != 0);
    if (!fluid) return false;

    // Surface height matches GetWaterBlockHeight units (0..16): source 14/16,
    // level n → (15-2n)/16, water above → full cell.
    unsigned short st = (idx < (int)cellStates.size()) ? cellStates[idx] : 0;
    float hFrac = 1.f;
    int above = CoordToIndex(bx, by + 1, bz);
    bool waterAbove = above >= 0 && above < (int)cellStates.size() &&
                      (cellStates[above] & 0x3fc0) != 0;
    if (!waterAbove) {
        int level = (int)((st & 0x1c00) >> 10);
        if ((st & 0xE000) == 0xE000) level = 0;
        int units = (level == 0) ? 0xe : (0xf - 2 * level);
        if (units < 1) units = 1;
        if (units > 16) units = 16;
        hFrac = (float)units / 16.f;
    }
    float surfaceY = (float)by + hFrac;
    return pos.y < surfaceY;
}

bool GridData::IsLiquidCell(int x, int y, int z) const {
    int idx = CoordToIndex(x, y, z);
    if (idx < 0 || idx >= (int)cellStates.size()) return false;
    return HasLiquidState(cellStates[idx]);
}

bool GridData::IsWaterFluidCell(int x, int y, int z) const {
    int idx = CoordToIndex(x, y, z);
    if (idx < 0 || idx >= (int)cellStates.size()) return false;
    return IsWaterFluidState(cellStates[idx]);
}

bool GridData::IsLavaFluidCell(int x, int y, int z) const {
    int idx = CoordToIndex(x, y, z);
    if (idx < 0 || idx >= (int)cellStates.size()) return false;
    return IsLavaFluidState(cellStates[idx]);
}

// OnLadder @ 0x7b090 / kiloblocks:
//   • test only lower kLadderHeight (1.0) of the body, not full height
//   • intersect ladder *selection* box (Y cropped to support BH/stairs)
//   • return wall normal so movement can climb when pushing into the ladder
bool GridData::OnLadder(const Vector& feet, const Vector& bodySize, const Vector& /*offset*/,
                        Vector* outNormal) const {
    const float kLadderHeight = 1.0f; // kiloblocks EntityPlayerSet
    const float halfW = bodySize.x * 0.5f;
    const float halfD = bodySize.z * 0.5f;
    const float h = kLadderHeight;
    const float px0 = feet.x - halfW, px1 = feet.x + halfW;
    const float py0 = feet.y,         py1 = feet.y + h;
    const float pz0 = feet.z - halfD, pz1 = feet.z + halfD;
    const int x0 = (int)std::floor(px0);
    const int x1 = (int)std::floor(px1 - 1e-6f);
    const int y0 = (int)std::floor(py0);
    const int y1 = (int)std::floor(py1 - 1e-6f);
    const int z0 = (int)std::floor(pz0);
    const int z1 = (int)std::floor(pz1 - 1e-6f);
    for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x)
    for (int z = z0; z <= z1; ++z) {
        int idx = CoordToIndex(x, y, z);
        if (idx < 0) continue;
        const Material* m = GetMaterial((int)cellTypes[idx]);
        if (!m || m->prop01() != 3) continue;
        unsigned short st = (idx < (int)cellStates.size()) ? cellStates[idx] : 0;
        int face = st & 7;
        // kiloblocks normals: face0→+X, 2→+Z, 3→-X, 5→-Z
        Vector nrm(0, 0, 0);
        switch (face) {
            case 0: nrm = Vector( 1.f, 0.f, 0.f); break;
            case 2: nrm = Vector( 0.f, 0.f, 1.f); break;
            case 3: nrm = Vector(-1.f, 0.f, 0.f); break;
            case 5: nrm = Vector( 0.f, 0.f,-1.f); break;
            default: continue;
        }
        Vector bmn, bmx;
        const_cast<GridData*>(this)->GetCellSelectionBox(idx, bmn, bmx);
        if (bmn.x <= px1 && px0 <= bmx.x &&
            bmn.y <= py1 && py0 <= bmx.y &&
            bmn.z <= pz1 && pz0 <= bmx.z) {
            if (outNormal) *outNormal = nrm;
            return true;
        }
    }
    return false;
}

void GridData::GetCellSelectionBox(int cellIndex, Vector& outMin, Vector& outMax) {
    // Binary GridData::GetCellSelectionBox @ ghidra (local cell units then + world).
    // BMT 1 / 4 (cross / cane):
    //   f15=1/16, f16=1, f18=8 (cell center in 1/16 units)
    //   minXZ = (8 - W) / 16, maxXZ = (W + 8) / 16, minY=0, maxY = H/16
    //   W=+0x18, H=+0x19 (LoadMaterials). Hitbox from cell bottom, centered XZ.
    int x = 0, y = 0, z = 0;
    IndexToWorldImpl(*this, cellIndex, x, y, z);
    float ox = (float)x, oy = (float)y, oz = (float)z;
    outMin = Vector(ox, oy, oz);
    outMax = Vector(ox + 1.f, oy + 1.f, oz + 1.f);
    if (cellIndex < 0 || cellIndex >= (int)cellTypes.size())
        return;
    unsigned char t = cellTypes[cellIndex];
    if (t == 0) return;
    const Material* m = GetMaterial((int)t);
    if (!m) return;
    uint8_t cls = m->prop01();
    unsigned short st = (cellIndex < (int)cellStates.size()) ? cellStates[cellIndex] : 0;

    if (cls == 1 || cls == 4) {
        // Binary @ 0x8f080 (objdump):
        //   f16=0.5, f18=8.0, f15=0.0625 (1/16)
        //   minXZ = (8 - W*0.5) * (1/16)
        //   maxXZ = (W*0.5 + 8) * (1/16)
        //   maxY  = H * (1/16); minY = 0
        const float kHalf = 0.5f;
        const float kCenter = 8.f;
        const float kInv16 = 0.0625f;
        float w = (float)m->sizeW();
        float h = (float)m->sizeH();
        float minXZ = (kCenter - w * kHalf) * kInv16;
        float maxXZ = (w * kHalf + kCenter) * kInv16;
        float maxY = h * kInv16;
        outMin = Vector(ox + minXZ, oy, oz + minXZ);
        outMax = Vector(ox + maxXZ, oy + maxY, oz + maxXZ);
        return;
    }
    if (cls == 0) {
        int ht = (int)m->height();
        if (ht <= 0 || ht > 16) ht = 16;
        float hh = (float)ht * (1.f / 16.f);
        float y0 = oy, y1 = oy + hh;
        if (st & 4) { y1 = oy + 1.f; y0 = y1 - hh; }
        outMin = Vector(ox, y0, oz);
        outMax = Vector(ox + 1.f, y1, oz + 1.f);
        return;
    }
    // Other classes: union of collision AABBs (stairs/fence/door/…)
    CellAabb boxes[16];
    int n = GetCellCollisionBoxArray(cellIndex, boxes, 16);
    if (n <= 0) return;
    outMin = boxes[0].mn;
    outMax = boxes[0].mx;
    for (int i = 1; i < n; ++i) {
        outMin.x = std::min(outMin.x, boxes[i].mn.x);
        outMin.y = std::min(outMin.y, boxes[i].mn.y);
        outMin.z = std::min(outMin.z, boxes[i].mn.z);
        outMax.x = std::max(outMax.x, boxes[i].mx.x);
        outMax.y = std::max(outMax.y, boxes[i].mx.y);
        outMax.z = std::max(outMax.z, boxes[i].mx.z);
    }
}

bool GridData::CellHasCollision(int cellIndex) const {
    if (cellIndex < 0 || cellIndex >= (int)cellTypes.size()) return false;
    unsigned char t = cellTypes[cellIndex];
    if (t == 0) return false;
    const Material* m = GetMaterial((int)t);
    if (!m) {
        return t != 5 && t != 11 && t != 10 && t != 20 &&
               t != 12 && t != 13 && t != 14 && t != 17 && t != 18;
    }
    uint8_t cls = m->prop01();
    // Binary: material[+0x06] Col gates solid physics. Col==0 → not solid
    // (plants/torch/ladder still have GetCellCollisionBoxArray AABBs for ray/break).
    // BMT 2 torch and BMT 3 ladder must never block Entity::Move or the player
    // cannot enter the ladder cell → OnLadder never sticks / climb fails.
    if (cls == 2 || cls == 3) return false;
    if (!m->col()) return false;
    return true;
}

int GridData::GetCellCollisionBoxArray(int cellIndex, CellAabb* out, int maxOut) const {
    if (!out || maxOut <= 0 || cellIndex < 0 || cellIndex >= (int)cellTypes.size())
        return 0;
    unsigned char t = cellTypes[cellIndex];
    if (t == 0) return 0;
    const Material* m = GetMaterial((int)t);
    int cx = 0, cy = 0, cz = 0;
    IndexToWorldImpl(*this, cellIndex, cx, cy, cz);
    float ox = (float)cx, oy = (float)cy, oz = (float)cz;
    if (!m) {
        if (!CellHasCollision(cellIndex)) return 0;
        out[0].mn = Vector(ox, oy, oz);
        out[0].mx = Vector(ox + 1.f, oy + 1.f, oz + 1.f);
        return 1;
    }
    uint8_t cls = m->prop01();
    unsigned short st = (cellIndex < (int)cellStates.size()) ? cellStates[cellIndex] : 0;
    int n = 0;
    auto push = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
        if (n >= maxOut) return;
        out[n].mn = Vector(x0, y0, z0);
        out[n].mx = Vector(x1, y1, z1);
        ++n;
    };

    // Col==0 does NOT disable ray / break / select — only Entity::Move collision
    // (CellHasCollision). Plants and any mat with W/H still need a pick AABB.
    if (cls == 1 || cls == 4 || (!m->col() && cls != 2 && cls != 3 && cls != 8)) {
        const float kHalf = 0.5f;
        const float kCenter = 8.f;
        const float kInv16 = 0.0625f;
        float w = (float)m->sizeW();
        float h = (float)m->sizeH();
        if (w <= 0.f) w = 16.f;
        if (h <= 0.f) h = 16.f;
        float minXZ = (kCenter - w * kHalf) * kInv16;
        float maxXZ = (w * kHalf + kCenter) * kInv16;
        float maxY = h * kInv16;
        if (maxY <= 0.f) maxY = 1.f;
        out[0].mn = Vector(ox + minXZ, oy, oz + minXZ);
        out[0].mx = Vector(ox + maxXZ, oy + maxY, oz + maxXZ);
        return 1;
    }
    // BMT 2 torch — state&7 = binary face (ConfigureState)
    if (cls == 2) {
        int face = st & 7;
        if (face == 0 || face == 2 || face == 3 || face == 5) {
            const float hw = 1.f / 16.f, inset = 3.f / 16.f;
            float y0 = oy + 3.f / 16.f, y1 = oy + 13.f / 16.f;
            if (face == 0)
                push(ox + inset - hw, y0, oz + 7.f / 16.f,
                     ox + inset + hw, y1, oz + 9.f / 16.f);
            else if (face == 3)
                push(ox + 1.f - inset - hw, y0, oz + 7.f / 16.f,
                     ox + 1.f - inset + hw, y1, oz + 9.f / 16.f);
            else if (face == 2)
                push(ox + 7.f / 16.f, y0, oz + inset - hw,
                     ox + 9.f / 16.f, y1, oz + inset + hw);
            else
                push(ox + 7.f / 16.f, y0, oz + 1.f - inset - hw,
                     ox + 9.f / 16.f, y1, oz + 1.f - inset + hw);
        } else if (face == 4) {
            push(ox + 7.f / 16.f, oy + 6.f / 16.f, oz + 7.f / 16.f,
                 ox + 9.f / 16.f, oy + 1.f, oz + 9.f / 16.f);
        } else {
            push(ox + 7.f / 16.f, oy, oz + 7.f / 16.f,
                 ox + 9.f / 16.f, oy + 10.f / 16.f, oz + 9.f / 16.f);
        }
        return n;
    }
    // BMT 3 ladder — thin plane against support wall; Y range matches support
    // height (kiloblocks LadderRange): partial BH slab / stairs half-step.
    // Face → support neighbour is OPPOSITE the stored face bit (face 0 → x-1).
    if (cls == 3) {
        int face = st & 7;
        float y0 = 0.f, y1 = 1.f;
        int sx = cx, sz = cz;
        bool haveSupport = false;
        if (face == 0) { sx = cx - 1; haveSupport = true; }
        else if (face == 3) { sx = cx + 1; haveSupport = true; }
        else if (face == 2) { sz = cz - 1; haveSupport = true; }
        else if (face == 5) { sz = cz + 1; haveSupport = true; }
        if (haveSupport) {
            int sidx = CoordToIndex(sx, cy, sz);
            if (sidx >= 0 && sidx < (int)cellTypes.size()) {
                const Material* sm = GetMaterial((int)cellTypes[sidx]);
                unsigned short ss = cellStates[sidx];
                if (sm && sm->prop01() == 0) {
                    int ht = (int)sm->height();
                    if (ht > 0 && ht < 16) {
                        if (!(ss & 4)) y1 = (float)ht * (1.f / 16.f);
                        else y0 = 1.f - (float)ht * (1.f / 16.f);
                    }
                } else if (sm && sm->prop01() == 6) {
                    // Match mesh: back face of stairs is full height; sides half.
                    int dir = (int)((ss + 2) & 3);
                    static const int kStairsBackFace[4] = {2, 3, 5, 0};
                    const bool isBack = (face == kStairsBackFace[dir]);
                    if (!isBack) {
                        if (!(ss & 4))
                            y1 = 0.5f;
                        else
                            y0 = 0.5f;
                    }
                    // isBack → y0=0, y1=1 (full)
                }
            }
        }
        // kiloblocks selection: thin slab on the support side of the cell
        if (face == 0)
            push(ox, oy + y0, oz + 0.0625f, ox + 0.1f, oy + y1, oz + 0.9375f);
        else if (face == 3)
            push(ox + 0.975f, oy + y0, oz + 0.0625f, ox + 1.f, oy + y1, oz + 0.9375f);
        else if (face == 2)
            push(ox + 0.0625f, oy + y0, oz, ox + 0.9375f, oy + y1, oz + 0.1f);
        else if (face == 5)
            push(ox + 0.0625f, oy + y0, oz + 0.975f, ox + 0.9375f, oy + y1, oz + 1.f);
        else
            push(ox, oy + y0, oz + 0.0625f, ox + 0.1f, oy + y1, oz + 0.9375f);
        return n;
    }

    // BMT 8 lamp — Col often 0; still need ray/break/activate AABB
    if (cls == 8) {
        // Match mesh LampBox128: attach 0 at low-x, 3 at high-x, 2 low-z, 5 high-z
        int attach = st & 7;
        int w = (int)m->sizeW(); if (w <= 0) w = 4;
        int h = (int)m->sizeH(); if (h <= 0) h = 2;
        if (w > 16) w = 16;
        if (h > 16) h = 16;
        int lo = 64 - w * 4, hi = 64 + w * 4; // 1/128 units
        int b0=lo, b1=lo, b2=lo, b3=hi, b4=hi, b5=hi;
        switch (attach) {
            case 0: b0=0; b1=lo; b2=lo; b3=h*8; b4=hi; b5=hi; break;
            case 1: b1=0; b0=lo; b2=lo; b3=hi; b5=hi; b4=h*8; break;
            case 2: b2=0; b0=lo; b1=lo; b3=hi; b4=hi; b5=h*8; break;
            case 3: b3=128; b0=128-h*8; b1=lo; b2=lo; b4=hi; b5=hi; break;
            case 4: b4=128; b1=128-h*8; b0=lo; b2=lo; b3=hi; b5=hi; break;
            case 5: b5=128; b2=128-h*8; b0=lo; b1=lo; b3=hi; b4=hi; break;
            default: break;
        }
        const float s = 1.f / 128.f;
        push(ox + b0*s, oy + b1*s, oz + b2*s,
             ox + b3*s, oy + b4*s, oz + b5*s);
        return n;
    }

    if (!m->col()) return 0;

    if (cls == 0) {
        int ht = (int)m->height();
        if (ht <= 0 || ht > 16) ht = 16;
        float h = (float)ht / 16.f;
        float y0 = oy, y1 = oy + h;
        if (st & 4) { y1 = oy + 1.f; y0 = y1 - h; }
        push(ox, y0, oz, ox + 1.f, y1, oz + 1.f);
        return n;
    }
    if (cls == 5) {
        // Post: mesh units 48..80 → 6/16..10/16 (binary 0x8ffc0)
        push(ox + 6.f/16.f, oy, oz + 6.f/16.f, ox + 10.f/16.f, oy + 1.f, oz + 10.f/16.f);
        // Arms toward connectable neighbours (BMT5/9 or full solid BMT0 MBI0 Col BH 0/16)
        auto can = [&](int nx, int ny, int nz) -> bool {
            int ni = CoordToIndex(nx, ny, nz);
            if (ni < 0) return false;
            const Material* nm = GetMaterial((int)cellTypes[ni]);
            if (!nm) return false;
            uint8_t bmt = nm->prop01();
            if (bmt == 5 || bmt == 9) return true;
            if (bmt != 0 || nm->prop02() != 0 || !nm->col()) return false;
            uint8_t bh = nm->height();
            return bh == 0 || bh == 0x10;
        };
        int wx = (int)ox, wy = (int)oy, wz = (int)oz;
        // Lower + upper rail collision slabs toward each connected side
        auto arm = [&](float x0, float y0, float z0, float x1, float y1, float z1) {
            push(x0, y0, z0, x1, y1, z1);
        };
        const float p0 = 6.f/16.f, p1 = 10.f/16.f;
        if (can(wx + 1, wy, wz)) {
            arm(ox + p1, oy + 6.f/16.f, oz + p0, ox + 1.f, oy + 9.f/16.f, oz + p1);
            arm(ox + p1, oy + 12.f/16.f, oz + p0, ox + 1.f, oy + 15.f/16.f, oz + p1);
        }
        if (can(wx - 1, wy, wz)) {
            arm(ox, oy + 6.f/16.f, oz + p0, ox + p0, oy + 9.f/16.f, oz + p1);
            arm(ox, oy + 12.f/16.f, oz + p0, ox + p0, oy + 15.f/16.f, oz + p1);
        }
        if (can(wx, wy, wz + 1)) {
            arm(ox + p0, oy + 6.f/16.f, oz + p1, ox + p1, oy + 9.f/16.f, oz + 1.f);
            arm(ox + p0, oy + 12.f/16.f, oz + p1, ox + p1, oy + 15.f/16.f, oz + 1.f);
        }
        if (can(wx, wy, wz - 1)) {
            arm(ox + p0, oy + 6.f/16.f, oz, ox + p1, oy + 9.f/16.f, oz + p0);
            arm(ox + p0, oy + 12.f/16.f, oz, ox + p1, oy + 15.f/16.f, oz + p0);
        }
        return n;
    }
    if (cls == 6) {
        // EXPS: decode (st+2)&3 → internal high side 0=+Z 1=−X 2=−Z 3=+X
        int facing = (st + 2) & 3;
        bool up = (st & 4) != 0;
        float yLow0 = up ? oy + 0.5f : oy;
        float yLow1 = yLow0 + 0.5f;
        float yHigh0 = up ? oy : oy + 0.5f;
        float yHigh1 = yHigh0 + 0.5f;
        push(ox, yLow0, oz, ox + 1.f, yLow1, oz + 1.f);
        float hx0=ox, hx1=ox+1.f, hz0=oz, hz1=oz+1.f;
        if (facing == 0)      { hz0 = oz + 0.5f; hz1 = oz + 1.f; }
        else if (facing == 1) { hx0 = ox; hx1 = ox + 0.5f; }
        else if (facing == 2) { hz0 = oz; hz1 = oz + 0.5f; }
        else                  { hx0 = ox + 0.5f; hx1 = ox + 1.f; }
        push(hx0, yHigh0, hz0, hx1, yHigh1, hz1);
        return n;
    }
    if (cls == 7) {
        static const int kDoorFaceBin[16] = {2,3,5,0,2,3,5,0,3,5,0,2,0,2,3,5};
        int panelBin = kDoorFaceBin[st & 0xf];
        float th = 3.f / 16.f;
        if (panelBin == 0) push(ox+1.f-th, oy, oz, ox+1, oy+1, oz+1);
        else if (panelBin == 3) push(ox, oy, oz, ox+th, oy+1, oz+1);
        else if (panelBin == 2) push(ox, oy, oz+1.f-th, ox+1, oy+1, oz+1);
        else if (panelBin == 5) push(ox, oy, oz, ox+1, oy+1, oz+th);
        else push(ox, oy, oz, ox+1, oy+1, oz+th);
        return n;
    }
    if (cls == 9) {
        // Gate collision ≈ mesh boxes (1/16 from 1/128 kiloblocks AddGateFace)
        auto p128 = [&](int a) { return (float)a / 128.f; };
        if (!(st & 1)) {
            // posts ±X
            push(ox + p128(0x70), oy, oz + p128(0x38), ox + p128(0x80), oy + 1.f, oz + p128(0x48));
            push(ox + p128(0), oy, oz + p128(0x38), ox + p128(0x10), oy + 1.f, oz + p128(0x48));
            if (st & 2) {
                const bool side = (st & 4) != 0;
                const int a0 = side ? 0x68 : 8, a1 = side ? 0x78 : 0x18;
                push(ox, oy + p128(0x10), oz + p128(a0), ox + p128(0x10), oy + 1.f, oz + p128(a1));
                push(ox + p128(0x70), oy + p128(0x10), oz + p128(a0), ox + 1.f, oy + 1.f, oz + p128(a1));
            } else {
                // centre bar + rails (not a solid slab)
                push(ox + p128(0x30), oy + p128(0x20), oz + p128(0x38),
                     ox + p128(0x50), oy + p128(0x70), oz + p128(0x48));
                push(ox + p128(0x10), oy + p128(0x10), oz + p128(0x38),
                     ox + p128(0x70), oy + p128(0x20), oz + p128(0x48));
                push(ox + p128(0x10), oy + p128(0x70), oz + p128(0x38),
                     ox + p128(0x70), oy + p128(0x80), oz + p128(0x48));
            }
        } else {
            push(ox + p128(0x38), oy, oz + p128(0x70), ox + p128(0x48), oy + 1.f, oz + 1.f);
            push(ox + p128(0x38), oy, oz, ox + p128(0x48), oy + 1.f, oz + p128(0x10));
            if (st & 2) {
                const bool side = (st & 4) != 0;
                const int a0 = side ? 0x68 : 8, a1 = side ? 0x78 : 0x18;
                push(ox + p128(a0), oy + p128(0x10), oz + p128(0x70),
                     ox + p128(a1), oy + 1.f, oz + 1.f);
                push(ox + p128(a0), oy + p128(0x10), oz,
                     ox + p128(a1), oy + 1.f, oz + p128(0x10));
            } else {
                push(ox + p128(0x38), oy + p128(0x20), oz + p128(0x30),
                     ox + p128(0x48), oy + p128(0x70), oz + p128(0x50));
                push(ox + p128(0x38), oy + p128(0x10), oz + p128(0x10),
                     ox + p128(0x48), oy + p128(0x20), oz + p128(0x70));
                push(ox + p128(0x38), oy + p128(0x70), oz + p128(0x10),
                     ox + p128(0x48), oy + p128(0x80), oz + p128(0x70));
            }
        }
        return n;
    }
    if (cls == 10) {
        int facing = (st + 2) & 3;
        bool open = (st & 8) != 0;
        bool top = (st & 4) != 0;
        float th = 3.f / 16.f;
        if (!open) {
            float y0 = top ? (oy + 1.f - th) : oy;
            push(ox, y0, oz, ox+1, y0 + th, oz+1);
        } else if (facing == 0) push(ox, oy, oz+1.f-th, ox+1, oy+1, oz+1);
        else if (facing == 1) push(ox, oy, oz, ox+th, oy+1, oz+1);
        else if (facing == 2) push(ox, oy, oz, ox+1, oy+1, oz+th);
        else push(ox+1.f-th, oy, oz, ox+1, oy+1, oz+1);
        return n;
    }
    push(ox, oy, oz, ox+1, oy+1, oz+1);
    return n;
}

// ActivateCell @ 0xa1a60
// Gate: type in [0x11, 0x11+0x41]; jumptable type-0x11.
// Type-swap pairs (state |= 0xC000):
//   17↔18 torch, 34↔35, 39↔40 furnace, 44↔45
// Open-bit toggle (state bit 0x08, |= 0xC000) for door/trapdoor/gate paths
// (types 63,67,75,78… and BMT 7 vertical pair walk).
bool GridData::ActivateCell(int cellIndex, const Vector* viewDir) {
    if (cellIndex < 0 || cellIndex >= (int)cellTypes.size())
        return false;
    unsigned char type = cellTypes[cellIndex];
    if (!IsActiveCellType(type))
        return false;

    unsigned short st = (cellIndex < (int)cellStates.size()) ? cellStates[cellIndex] : 0;
    int wx = 0, wy = 0, wz = 0;
    IndexToWorldImpl(*this, cellIndex, wx, wy, wz);

    auto swapType = [&](unsigned char toType) {
        unsigned short ns = (unsigned short)(st | 0xC000);
        SetCell(wx, wy, wz, toType, ns);
        return true;
    };
    switch (type) {
        case 17: return swapType(18); // Torch → Active Torch
        case 18: return swapType(17);
        case 34: return swapType(35);
        case 35: return swapType(34);
        case 39: return swapType(40); // Furnace ↔ Active Furnace
        case 40: return swapType(39);
        case 44: return swapType(45);
        case 45: return swapType(44);
        // BMT=8 Small Lamp ↔ Active Small Lamp (blocks.txt 68 / 69)
        case 68: return swapType(69);
        case 69: return swapType(68);
        // Binary/kiloblocks ActivateCell: sponge-like liquid sources
        // type 70 → water source (state 0xE000), type 81 → lava source (0xC3C0).
        // If flow can leave downward → pure source; else air then flowing + FindFlow.
        case 70:
        case 81: {
            // kiloblocks ActivateCell 70/81: melts in place to type0+liquid.
            // can fall down → pure source; else FindFlow nibble | liquid.
            // NEVER writes the cell below — only this cell becomes liquid.
            const unsigned short liquid = (type == 70)
                ? (unsigned short)WATER_SOURCE_STATE   // 0xE000
                : (unsigned short)LAVA_SOURCE_STATE;   // 0xC3C0
            int down = IsFlowAllowed(cellIndex, FlowYN);
            int below = CoordToIndex(wx, wy - 1, wz);
            bool canFall = (down != 0) &&
                (wy <= originY || below < 0 ||
                 (IsFlowAllowed(below, FlowYP) & down) != 0);
            unsigned short ns;
            if (canFall) {
                ns = liquid;
            } else {
                // interim clear then flowing (kiloblocks double SetCell)
                SetCell(wx, wy, wz, 0, 0xC000);
                ns = (unsigned short)(FindFlow(wx, wy, wz, cellIndex, 7) | liquid);
            }
            SetCell(wx, wy, wz, 0, (unsigned short)(ns | STATE_BIT_4000));
            if (type == 70)
                SpreadWater(wx, wy, wz, 0);
            else
                SpreadLava(wx, wy, wz, 0);
            return true;
        }
        default: break;
    }

    const Material* mat = GetMaterial((int)type);
    const uint8_t bmt = mat ? mat->prop01() : 0;

    // Gate BMT9: bit0 = axis, bit1 = open, bit2 = open side (kiloblocks ActivateCell)
    if (bmt == 9) {
        // bit1 toggle open; when opening, bit2 = side away from player (kiloblocks)
        uint16_t tbit = (uint16_t)((st & 2) ? (st & ~2) : (st | 2));
        uint16_t ns = (uint16_t)(tbit & ~4);
        if (tbit & 2) {
            // kiloblocks: v = (axis bit0)? viewDir.x : viewDir.z; if v>=0 set bit2
            float vx = 0.f, vz = 0.f;
            if (viewDir) { vx = viewDir->x; vz = viewDir->z; }
            const float v = (st & 1) ? vx : vz;
            if (v >= 0.f) ns = (uint16_t)(tbit | 4);
            else ns = tbit;
        }
        ns = (uint16_t)(ns | 0xC000);
        SetCell(wx, wy, wz, type, ns);
        // Stacked gates Y±1
        for (int dy : {+1, -1}) {
            for (int yy = wy + dy; ; yy += dy) {
                int nidx = CoordToIndex(wx, yy, wz);
                if (nidx < 0 || nidx >= (int)cellTypes.size()) break;
                unsigned char nt = cellTypes[nidx];
                const Material* nm = GetMaterial((int)nt);
                if (!nm || nm->prop01() != 9) break;
                unsigned short os = cellStates[nidx];
                uint16_t ot = (uint16_t)((os & 2) ? (os & ~2) : (os | 2));
                uint16_t on = (uint16_t)(ot & ~4);
                if (ot & 2) on = (uint16_t)(ot | (ns & 4));
                if (((on ^ ns) & 7) != 0) break;
                SetCell(wx, yy, wz, nt, (uint16_t)(on | 0xC000));
            }
        }
        return true;
    }

    // Door BMT7 / trapdoor BMT10: toggle open bit 0x08 (doorToggle)
    if (bmt == 7 || bmt == 10) {
        unsigned short newSt = (unsigned short)((st & 0x08) ? (st & ~0x08) : (st | 0x08));
        newSt = (unsigned short)(newSt | 0xC000);
        SetCell(wx, wy, wz, type, newSt);
        if (bmt == 7) {
            // Vertical door pair: matching panel face before toggle
            static const int kDoorFaceBin[16] = {2,3,5,0,2,3,5,0,3,5,0,2,0,2,3,5};
            const int f0 = kDoorFaceBin[st & 0xf];
            const int f1 = kDoorFaceBin[newSt & 0xf];
            auto tryPair = [&](int dy) {
                for (int yy = wy + dy; ; yy += dy) {
                    int nidx = CoordToIndex(wx, yy, wz);
                    if (nidx < 0 || nidx >= (int)cellTypes.size()) break;
                    unsigned char nt = cellTypes[nidx];
                    const Material* nm = GetMaterial((int)nt);
                    if (!nm || nm->prop01() != 7) break;
                    unsigned short os = cellStates[nidx];
                    if (kDoorFaceBin[os & 0xf] != f0) break;
                    unsigned short nn = (unsigned short)((os & 0x08) ? (os & ~0x08) : (os | 0x08));
                    if (kDoorFaceBin[nn & 0xf] != f1) break;
                    SetCell(wx, yy, wz, nt, (unsigned short)(nn | 0xC000));
                }
            };
            tryPair(+1);
            tryPair(-1);
        }
        return true;
    }

    // Generic open-bit for any other active type still using bit8
    unsigned short newSt = (unsigned short)((st & 0x08) ? (st & ~0x08) : (st | 0x08));
    newSt = (unsigned short)(newSt | 0xC000);
    SetCell(wx, wy, wz, type, newSt);
    return true;
}

bool GridData::IsActiveCellType(unsigned char blockType) const {
    // Binary IsActiveCell @ 0xa1a20: b = type-0x11; if (b > 0x41) return 0;
    // else jump table → only 18 entries land on `mov eax,1; ret` (0xa1a58).
    static const unsigned char kActive[] = {
        17, 18, 34, 35, 39, 40, 44, 45,
        67, 68, 69, 70, 71, 78, 79, 80, 81, 82
    };
    for (unsigned char t : kActive)
        if (t == blockType) return true;
    // BMT 7/8/9/10 also activate via material class (doors / small lamps / gates)
    const Material* m = GetMaterial((int)blockType);
    if (m) {
        uint8_t bmt = m->prop01();
        if (bmt == 7 || bmt == 8 || bmt == 9 || bmt == 10) return true;
    }
    return false;
}

GridData::LeavesQuality GridData::GetLeavesQuality() const {
    return leavesQuality_; // +0xec
}
void GridData::SetLeavesQuality(LeavesQuality q) {
    // Binary GridData::SetLeavesQuality @ 0x…:
    //   if (+0xec != q) { +0xec = q; for every region slot: *(region+0x1a)=1; }
    // Our Region dirty flag is +0x1f; mark every XZ column + sparse dirty list
    // so EnsureRegionMeshes rebuilds without waiting for SetCell.
    if (leavesQuality_ == q) return;
    leavesQuality_ = q;
    for (size_t i = 0; i < regions_.size(); ++i) {
        Region& r = regions_[i];
        if (r.dirty() == 0) {
            r.dirty() = 1;
            r.active() = 1;
            dirtyRegionIndices_.push_back((int)i);
        }
    }
    meshesDirty_ = true;
}

// GridData::Resize @ 0x81fb0 — align bounds to 16, expand/rebind storage
bool GridData::Resize(int minX, int minY, int minZ, int maxX, int maxY, int maxZ, int /*flags*/) {
    // GridData::Resize @ 0x81fb0 — align each of first three extent args to 16 when misaligned
    auto alignExtent = [](int v) -> int {
        // From 0x81feb..0x82011: if (v & 0xf) != 0, for non-negative: (v+15)&~15
        // (binary also has a +0x10 branch when remainder path taken differently; extents from
        // draw-distance table are already multiples of 16/32 so path usually hits aligned case)
        if ((v & 15) == 0) return v;
        if (v >= 0) return (v + 15) & ~15;
        int n = -v;
        n = (n + 15) & ~15;
        return -n;
    };
    int a0 = alignExtent(minX);
    int a1 = alignExtent(minY);
    int a2 = alignExtent(minZ);
    int a3 = alignExtent(maxX);
    int a4 = alignExtent(maxY);
    int a5 = alignExtent(maxZ);

    Vector newMin{(float)std::min(a0, a3), (float)std::min(a1, a4), (float)std::min(a2, a5)};
    Vector newMax{(float)std::max(a0, a3), (float)std::max(a1, a4), (float)std::max(a2, a5)};

    // Early-out if size fields unchanged (binary cmp this+0x44 / +0x48 family)
    if (newMin.x == worldMin.x && newMin.y == worldMin.y && newMin.z == worldMin.z &&
        newMax.x == worldMax.x && newMax.y == worldMax.y && newMax.z == worldMax.z) {
        return true;
    }

    int ox = originX, oy = originY, oz = originZ;
    int oldSX = sizeX, oldSY = sizeY, oldSZ = sizeZ;
    int oldBiasX = biasX_, oldBiasZ = biasZ_;
    std::vector<unsigned char> oldTypes = cellTypes;
    std::vector<unsigned short> oldStates = cellStates;

    worldMin = newMin;
    worldMax = newMax;
    originX = (int)worldMin.x;
    originY = (int)worldMin.y;
    originZ = (int)worldMin.z;
    sizeX = (int)(worldMax.x - worldMin.x);
    sizeY = (int)(worldMax.y - worldMin.y);
    sizeZ = (int)(worldMax.z - worldMin.z);
    // Cap resident size — Resize is for the active window, not the full logical world
    static const int kMaxResX = 192, kMaxResY = 256, kMaxResZ = 192;
    if (sizeX > kMaxResX) sizeX = kMaxResX;
    if (sizeY > kMaxResY) sizeY = kMaxResY;
    if (sizeZ > kMaxResZ) sizeZ = kMaxResZ;
    if (sizeX < 16) sizeX = 16;
    if (sizeY < 16) sizeY = 16;
    if (sizeZ < 16) sizeZ = 16;
    sizeX = (sizeX + 15) & ~15;
    sizeZ = (sizeZ + 15) & ~15;

    size_t n = (size_t)sizeX * (size_t)sizeY * (size_t)sizeZ;
    cellTypes.assign(n, 0);
    cellStates.assign(n, 0);
    SetWindow(originX, originZ); // base/ring/bias for new size

    // Copy overlap via coordinate API (dest = pure PosMod; src uses snapshot bias/window).
    const std::vector<unsigned char>* srcT = storeTypes_.empty() ? &oldTypes : &storeTypes_;
    const std::vector<unsigned short>* srcS = storeStates_.empty() ? &oldStates : &storeStates_;
    int srcOX = storeTypes_.empty() ? ox : storeOriginX_;
    int srcOY = storeTypes_.empty() ? oy : storeOriginY_;
    int srcOZ = storeTypes_.empty() ? oz : storeOriginZ_;
    int srcSX = storeTypes_.empty() ? oldSX : storeSizeX_;
    int srcSY = storeTypes_.empty() ? oldSY : storeSizeY_;
    int srcSZ = storeTypes_.empty() ? oldSZ : storeSizeZ_;
    int srcBX = storeTypes_.empty() ? oldBiasX : storeBiasX_;
    int srcBZ = storeTypes_.empty() ? oldBiasZ : storeBiasZ_;
    auto srcPhysicalIndex = [&](int wx, int wy, int wz) -> int {
        int lx = wx - srcOX, ly = wy - srcOY, lz = wz - srcOZ;
        if (lx < 0 || ly < 0 || lz < 0 || lx >= srcSX || ly >= srcSY || lz >= srcSZ)
            return -1;
        // Snapshot may be old bias or pure-mod (bias==PosMod(origin,size)).
        int px = PosModGrid(lx + srcBX, srcSX);
        int pz = PosModGrid(lz + srcBZ, srcSZ);
        return px + srcSX * (ly + srcSY * pz);
    };
    if (!srcT->empty() && srcSX > 0 && srcSY > 0 && srcSZ > 0) {
        int x0 = std::max(originX, srcOX);
        int y0 = std::max(originY, srcOY);
        int z0 = std::max(originZ, srcOZ);
        int x1 = std::min(originX + sizeX, srcOX + srcSX);
        int y1 = std::min(originY + sizeY, srcOY + srcSY);
        int z1 = std::min(originZ + sizeZ, srcOZ + srcSZ);
        for (int z = z0; z < z1; ++z)
        for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            int si = srcPhysicalIndex(x, y, z);
            int di = CoordToIndex(x, y, z);
            if (si < 0 || di < 0) continue;
            if ((size_t)si < srcT->size() && (size_t)di < cellTypes.size()) {
                cellTypes[(size_t)di] = (*srcT)[(size_t)si];
                if ((size_t)si < srcS->size())
                    cellStates[(size_t)di] = (*srcS)[(size_t)si];
            }
        }
    }
    aux4000L0_.assign((n >> 4) + 1, 0);
    aux4000L1_.assign((n >> 8) + 1, 0);
    aux4000L2_.assign((n >> 12) + 1, 0);
    aux4000L3_.assign((n >> 16) + 1, 0);
    columns_.clear();
    EnsureColumnsSize(); // fresh worldX/Z for new resident window
    InitRegions();
    SyncHierarchyFromStates();
    meshesDirty_ = true;
    return true;
}

// GridData::Store @ 0xa3770 — StopProcessing, mark region flags 0xff, snapshot cell buffers
void GridData::Store() {
    // Binary also writes 0x7fffffff to +0x20/+0x24 and fills region-tag bytes with 0xff.
    storeTypes_ = cellTypes;
    storeStates_ = cellStates;
    storeOriginX_ = originX;
    storeOriginY_ = originY;
    storeOriginZ_ = originZ;
    storeSizeX_ = sizeX;
    storeSizeY_ = sizeY;
    storeSizeZ_ = sizeZ;
    storeBiasX_ = biasX_;
    storeBiasZ_ = biasZ_;
}

// GridData::Restore @ 0xa4d50 — re-materialize near player from stored snapshot
void GridData::Restore(const Vector& /*playerPos*/) {
    if (storeTypes_.empty()) return;
    // Full binary restores streaming chunks around player; host path copies overlap via Resize.
    // If sizes match, direct copy:
    if (storeSizeX_ == sizeX && storeSizeY_ == sizeY && storeSizeZ_ == sizeZ &&
        storeOriginX_ == originX && storeOriginY_ == originY && storeOriginZ_ == originZ) {
        cellTypes = storeTypes_;
        cellStates = storeStates_;
        // Physical layout matches snapshot only with the same bias.
        biasX_ = storeBiasX_;
        biasZ_ = storeBiasZ_;
    }
    meshesDirty_ = true;
}

// GridData::InvalidateLighting @ 0x798f0 — zero light map (+0x7c count +0x88) and hierarchy
void GridData::InvalidateLighting() {
    // Binary InvalidateLighting: zero light[] + hierarchy, UpdateSunRays, UpdateLightMap.
    // Host: mark every region dirty so EnsureRegionMeshes rebuilds vertex colors from LUT.
    for (size_t i = 0; i < regions_.size(); ++i) {
        Region& r = regions_[i];
        if (r.dirty() == 0) {
            r.dirty() = 1;
            r.active() = 1;
            dirtyRegionIndices_.push_back((int)i);
        }
    }
    meshesDirty_ = true;
}


void GridData::Region::Init(int rx, int ry, int rz) {
    // Binary Region::Init @ 0x9af10: +8/+c/+10 = args; +0/+4 = 0x7fffffff
    x = rx; y = ry; z = rz;
    unknown0 = unknown1 = 0x7fffffff;
    flag18() = 0;
    flag19() = 0;
    active() = 0;
    dirty() = 0;
}
void GridData::Region::Free() {
    // Binary Region::Free @ 0x9af40: clears +0x18 and releases mesh resources
    flag18() = 0;
    flag19() = 0;
    dirty() = 0;
    active() = 0;
}



unsigned int GridData::EncodeWorldPos(int x, int z) {
    // Ghidra @ 0xb2300: param_1=x, param_2=z
    // return ((z>>4)+0x8000)<<16 | (x>>4)+0x8000  — Z high, X low
    if (z < 0) z += 15;
    if (x < 0) x += 15;
    return (unsigned int)(((z >> 4) + 0x8000) << 16) | (unsigned int)((x >> 4) + 0x8000);
}

void GridData::DecodeWorldPos(int& x, int& z, unsigned int key) {
    x = (int)((key & 0xffff) - 0x8000) * 16;
    z = (int)((key >> 16) - 0x8000) * 16;
}

void GridData::MarkModifiedRegions() {
    // Original @ 0x7aad0 — walks dirty cells and flags region entries.
    // Stub must NOT raise meshesDirty_ alone: that triggered full-world
    // EnsureRegionMeshes when dirtyRegions_ was empty (constant hitch).
    // SetCell already MarkRegionDirty + meshesDirty_ for real edits.
}

void GridData::Invalidate() {
    // Original @ 0x794a0 — forces full mesh rebuild
    MarkModifiedRegions();
}




// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// BoxLineSegIntersect @ 0xb3520 — AABB vs segment; writes entry t, exit t, face.
//
// Binary face codes written to param_7 (confirmed via pdg + GetAddingPosition
// jumptable @ 0x99320 → offsets x±1 / y±1 / z±1):
//   0 = XP (+X face)   3 = XN (−X face)
//   1 = YP (+Y face)   4 = YN (−Y face)
//   2 = ZP (+Z face)   5 = ZN (−Z face)
//
// Face is the face of the box that the segment *enters* through (tEnter plane).
// When going +axis, entry is at box min → negative-side face (XN=3, YN=4, ZN=5).
// When going −axis, entry is at box max → positive-side face (XP=0, YP=1, ZP=2).
// ---------------------------------------------------------------------------
static bool BoxLineSegIntersect(const Vector& bmin, const Vector& bmax,
                                const Vector& from, const Vector& to,
                                float& outTEnter, float& outTExit, int& outFace) {
    const float dx = to.x - from.x;
    const float dy = to.y - from.y;
    const float dz = to.z - from.z;
    const float eps = 1e-8f;

    float tEnter = 0.f;
    float tExit = 1.f;
    int face = -1;

    auto axis = [&](float p, float d, float mn, float mx, int faceMin, int faceMax) -> bool {
        if (std::fabs(d) < eps) {
            return p >= mn && p <= mx;
        }
        float inv = 1.f / d;
        float tA = (mn - p) * inv;
        float tB = (mx - p) * inv;
        int fA = faceMin;
        int fB = faceMax;
        if (tA > tB) {
            float tmp = tA; tA = tB; tB = tmp;
            int tf = fA; fA = fB; fB = tf;
        }
        if (tA > tEnter) {
            tEnter = tA;
            face = fA;
        }
        if (tB < tExit)
            tExit = tB;
        return tEnter <= tExit;
    };

    // X: min plane → face 3 (XN), max plane → face 0 (XP)
    // Y: min plane → face 4 (YN), max plane → face 1 (YP)
    // Z: min plane → face 5 (ZN), max plane → face 2 (ZP)
    if (!axis(from.x, dx, bmin.x, bmax.x, 3, 0)) return false;
    if (!axis(from.y, dy, bmin.y, bmax.y, 4, 1)) return false;
    if (!axis(from.z, dz, bmin.z, bmax.z, 5, 2)) return false;
    if (tExit < 0.f || tEnter > 1.f) return false;
    if (tEnter < 0.f) tEnter = 0.f;
    if (face < 0) face = 0;

    outTEnter = tEnter;
    outTExit = tExit;
    outFace = face;
    return true;
}

static bool ClipRayAABB(const Vector& from, const Vector& to,
                        const Vector& bmin, const Vector& bmax,
                        float& t0, float& t1) {
    int face = -1;
    return BoxLineSegIntersect(bmin, bmax, from, to, t0, t1, face);
}

// FindFirstUsedCell @ 0x79dd0 (2541 B)
// Binary path on non-air cell:
//   GetCellCollisionBoxArray → for each AABB BoxLineSegIntersect → keep nearest
//   then GetCellSelectionBox + BoxLineSegIntersect again for final face/t
// Face comes from BoxLineSegIntersect, NOT from DDA step axis.
bool GridData::FindFirstUsedCell(const Vector& from, const Vector& to,
                                 float& outT, int& outCellIndex, int& outFace) {
    outT = 0.f;
    outCellIndex = -1;
    outFace = -1;
    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0) return false;

    Vector wbmin((float)originX, (float)originY, (float)originZ);
    Vector wbmax((float)(originX + sizeX), (float)(originY + sizeY), (float)(originZ + sizeZ));

    float t0, t1;
    if (!ClipRayAABB(from, to, wbmin, wbmax, t0, t1)) return false;
    if (t0 < 0.f) t0 = 0.f;
    if (t1 > 1.f) t1 = 1.f;

    float dx = to.x - from.x, dy = to.y - from.y, dz = to.z - from.z;
    float ex = from.x + dx * t0;
    float ey = from.y + dy * t0;
    float ez = from.z + dz * t0;

    int x = (int)std::floor(ex);
    int y = (int)std::floor(ey);
    int z = (int)std::floor(ez);
    if (x < originX) x = originX;
    if (y < originY) y = originY;
    if (z < originZ) z = originZ;
    if (x >= originX + sizeX) x = originX + sizeX - 1;
    if (y >= originY + sizeY) y = originY + sizeY - 1;
    if (z >= originZ + sizeZ) z = originZ + sizeZ - 1;

    int stepX = dx > 0.f ? 1 : (dx < 0.f ? -1 : 0);
    int stepY = dy > 0.f ? 1 : (dy < 0.f ? -1 : 0);
    int stepZ = dz > 0.f ? 1 : (dz < 0.f ? -1 : 0);

    auto frac = [](float v) { return v - std::floor(v); };
    float tMaxX = 1e30f, tMaxY = 1e30f, tMaxZ = 1e30f;
    float tDeltaX = 1e30f, tDeltaY = 1e30f, tDeltaZ = 1e30f;
    float t = t0;
    if (stepX != 0) {
        tMaxX = t0 + ((stepX > 0) ? (1.f - frac(ex)) : (frac(ex) > 0 ? frac(ex) : 1.f)) / std::fabs(dx);
        tDeltaX = 1.f / std::fabs(dx);
    }
    if (stepY != 0) {
        tMaxY = t0 + ((stepY > 0) ? (1.f - frac(ey)) : (frac(ey) > 0 ? frac(ey) : 1.f)) / std::fabs(dy);
        tDeltaY = 1.f / std::fabs(dy);
    }
    if (stepZ != 0) {
        tMaxZ = t0 + ((stepZ > 0) ? (1.f - frac(ez)) : (frac(ez) > 0 ? frac(ez) : 1.f)) / std::fabs(dz);
        tDeltaZ = 1.f / std::fabs(dz);
    }

    // Binary: GetCellCollisionBoxArray returns 0 for non-solid → DDA continues.
    for (int i = 0; i < 512 && t <= t1; ++i) {
        int cidx = CoordToIndex(x, y, z);
        if (cidx >= 0 && cidx < (int)cellTypes.size()) {
            CellAabb boxes[16];
            int n = GetCellCollisionBoxArray(cidx, boxes, 16);
            if (n > 0) {
                float bestT = 1.f;
                int bestFace = -1;
                bool any = false;
                for (int bi = 0; bi < n; ++bi) {
                    float te = 0.f, tx = 1.f;
                    int fc = -1;
                    if (BoxLineSegIntersect(boxes[bi].mn, boxes[bi].mx, from, to, te, tx, fc)) {
                        if (te < bestT) {
                            bestT = te;
                            bestFace = fc;
                            any = true;
                        }
                    }
                }
                if (any) {
                    // Binary: refine with GetCellSelectionBox + BoxLineSegIntersect
                    Vector smin, smax;
                    GetCellSelectionBox(cidx, smin, smax);
                    float te = 0.f, tx = 1.f;
                    int fc = -1;
                    if (BoxLineSegIntersect(smin, smax, from, to, te, tx, fc)) {
                        bestT = te;
                        bestFace = fc;
                    }
                    outT = bestT;
                    outCellIndex = cidx;
                    outFace = bestFace;
                    return true;
                }
            }
        }
        // DDA step (region flag +0x1e approximated as always active)
        if (tMaxX < tMaxY) {
            if (tMaxX < tMaxZ) {
                t = tMaxX; tMaxX += tDeltaX; x += stepX;
            } else {
                t = tMaxZ; tMaxZ += tDeltaZ; z += stepZ;
            }
        } else {
            if (tMaxY < tMaxZ) {
                t = tMaxY; tMaxY += tDeltaY; y += stepY;
            } else {
                t = tMaxZ; tMaxZ += tDeltaZ; z += stepZ;
            }
        }
        if (x < originX || y < originY || z < originZ ||
            x >= originX + sizeX || y >= originY + sizeY || z >= originZ + sizeZ)
            break;
    }
    return false;
}

// IsHidden (0xa3340, 432 B)
// Called with region coords (cell>>4). Checks region metadata tables against
// coordinate ranges and a byte array (values 0xff = sentinel).
// Exact semantics unresolved (likely leaves-quality / LOD culling).
// Until region tables at the referenced offsets are mapped, return false
// (not hidden) so solid blocks are never incorrectly skipped.
bool GridData::IsHidden(int /*regionCoordA*/, int /*regionCoordB*/) const {
    return false; // unresolved — see AUDIT
}

// ---------------------------------------------------------------------------
// TracePoint (0x7c050) — dual path orchestrator
// ---------------------------------------------------------------------------
void GridData::TracePoint(const Vector& from, const Vector& to,
                          GridDataTraceResult& result, void* /*entity*/) {
    result.Clear();

    // Path 1: entity tracers at +0xc54/+0xc58
    // Original: for each tracer, virtual call +0x7c(from,to,result); OR hit flag.
    // Entity-tracer list ownership/registration not yet recovered — empty.

    // Path 2: FindFirstUsedCell + IsHidden
    // Binary TracePoint @ 0x7c050:
    //   face = local_20[0] from FindFirstUsedCell (BoxLineSegIntersect), written
    //   to result+0x14. Must NOT re-derive face from look-vector dominant axis.
    float t = 0.f;
    int cellIndex = -1;
    int face = -1;
    if (!FindFirstUsedCell(from, to, t, cellIndex, face)) return;
    if (cellIndex < 0) return;

    // Decode cell coords via ring-aware inverse (physical index → world).
    int cx = 0, cy = 0, cz = 0;
    IndexToWorldImpl(*this, cellIndex, cx, cy, cz);

    // IsHidden filter (region coords = floor_div16)
    auto reg = [](int v) { return (v < 0) ? (v + 15) >> 4 : v >> 4; };
    if (IsHidden(reg(cx), reg(cz))) {
        // Original continues search; for now accept miss (rare with IsHidden=false)
        return;
    }

    float dx = to.x - from.x, dy = to.y - from.y, dz = to.z - from.z;
    result.hit = true;
    result.cellIndex = cellIndex;
    result.cellX = cx; result.cellY = cy; result.cellZ = cz;
    result.distance = t;
    result.blockType = cellTypes[cellIndex];
    result.hitPos = Vector(from.x + dx * t, from.y + dy * t, from.z + dz * t);
    // Binary: *(result+0x14) = face from FindFirstUsedCell / BoxLineSegIntersect
    // Enum: 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN
    if (face < 0) {
        // BoxLineSegIntersect default when entry t clamped to 0 (ray origin inside)
        face = 1; // binary FindFirstUsedCell sets local_20[0]=1 when == -1
    }
    result.face = face;
}

// FullHeightBlockVariant @ 0x98f20
// BMT==0 && height!=0x10: scan materials for height==0x10 with matching UV faces
// (memcmp Uxp..Uzn and Vxp..Vzn). Returns that full type id when found.
bool GridData::FullHeightBlockVariant(unsigned char partialType, unsigned char* outFullType) const {
    if (materials.empty() || partialType >= materials.size()) return false;
    const Material& src = materials[partialType];
    if (src.prop01() != 0) return false;
    if (src.height() == 0x10) return false;
    for (int i = 1; i < (int)materials.size(); ++i) {
        const Material& cand = materials[i];
        if (cand.height() != 0x10) continue;
        // Binary: memcmp mat+0x0c.. (6 U) and mat+0x12.. (6 V)
        if (std::memcmp(&cand.raw[0x0c], &src.raw[0x0c], 6) != 0) continue;
        if (std::memcmp(&cand.raw[0x12], &src.raw[0x12], 6) != 0) continue;
        if (outFullType) *outFullType = (unsigned char)i;
        return true;
    }
    if (outFullType) *outFullType = partialType;
    return false;
}


// SAU (+0x05) — binary ConfigureState @ 0x997f0 ONLY consumer of mat[+0x05]:
//   *sauOut = mat[+0x05];
//   if (SAU && type∈{0x18,0x19}):  // Sand / Gravel
//     if (localY < 1 || types[cell - sizeX] != 0) *sauOut = false;
// EntityPlayer maps sauOut→place mode 2 vs 1; BOTH modes only SetCell at the
// same index (FixedUpdate / FixedPostUpdate). No FallingSand entity, no SAU
// tick, no multi-cell settle in this .so (xrefs of mat[+0x05] exhausted).

bool GridData::ComputeSauPlaceFlag(unsigned char blockType, int cellIndex) const {
    // Binary ConfigureState @ 0x997f0:
    //   *param_6 = mat[+0x05];
    //   if (SAU && (type-0x18) < 2) {  // Sand/Gravel only
    //     y = index → local Y; if (y < 1 || types[index - sizeX] != 0) *param_6 = false;
    //   }
    if (materials.empty() || blockType >= materials.size()) return false;
    if (!materials[blockType].sau()) return false;
    if (blockType != 0x18 && blockType != 0x19) return true;
    if (cellIndex < 0 || cellIndex >= (int)cellTypes.size()) return false;
    int y = (cellIndex / sizeX) % sizeY;
    if (y < 1) return false; // *param_6 = false
    int below = cellIndex - sizeX;
    if (below < 0 || below >= (int)cellTypes.size()) return false;
    if (cellTypes[below] != 0) return false; // *param_6 = false when support present
    return true; // unsupported → SAU flag stays
}

// =============================================================================
// SELF-MADE EXTENSION — visible SAU fall (NOT in binary .so)
// -----------------------------------------------------------------------------
// Binary only sets place mode from SAU flag; both modes SetCell in-place.
// This extension keeps the same support test (type below == 0 / y>=1) but moves
// the block ONE cell down per TickSau period so motion is stepwise, not an
// instant multi-cell teleport.
// DO NOT strip in binary-cleanup passes unless the user explicitly asks.
// =============================================================================

void GridData::ScheduleSauCheck(int worldX, int worldY, int worldZ) {
    int idx = CoordToIndex(worldX, worldY, worldZ);
    if (idx < 0 || idx >= (int)cellTypes.size()) return;
    unsigned char t = cellTypes[idx];
    if (t == 0) return;
    const Material* mat = GetMaterial((int)t);
    if (!mat || !mat->sau()) return;
    if (!ComputeSauPlaceFlag(t, idx)) return;
    for (int q : sauPending_)
        if (q == idx) return;
    sauPending_.push_back(idx);
}

void GridData::TickSau(int dtMs, int periodMs, int maxSteps) {
    if (periodMs < 16) periodMs = 16;
    sauClockMs_ += dtMs;
    if (sauClockMs_ < sauDeadlineMs_) return;
    sauDeadlineMs_ = sauClockMs_ + periodMs;
    if (sauPending_.empty() || maxSteps <= 0) return;

    // Snapshot queue so ScheduleSauCheck during processing only affects next wave
    std::vector<int> cur = std::move(sauPending_);
    sauPending_.clear();
    int steps = 0;
    for (int idx : cur) {
        if (steps >= maxSteps) {
            // defer remainder
            bool dup = false;
            for (int q : sauPending_) if (q == idx) { dup = true; break; }
            if (!dup) sauPending_.push_back(idx);
            continue;
        }
        if (idx < 0 || idx >= (int)cellTypes.size()) continue;
        unsigned char t = cellTypes[idx];
        if (t == 0) continue;
        const Material* mat = GetMaterial((int)t);
        if (!mat || !mat->sau()) continue;
        if (!ComputeSauPlaceFlag(t, idx)) continue;

        int wx = 0, wy = 0, wz = 0;
        IndexToWorldImpl(*this, idx, wx, wy, wz);

        int below = CoordToIndex(wx, wy - 1, wz);
        if (below < 0) continue; // bottom of world — remain (no void-delete in binary)
        if (cellTypes[below] != 0) continue;

        unsigned short st = cellStates[idx];
        SetCell(wx, wy, wz, 0, 0);
        SetCell(wx, wy - 1, wz, t, st);
        ++steps;

        // New cell may still be unsupported → schedule next step
        ScheduleSauCheck(wx, wy - 1, wz);
        // Column above may have lost support
        ScheduleSauCheck(wx, wy + 1, wz);
    }
}



// GetAddingPosition @ 0x99240
// Binary face jumptable (disasm 0x99320 / targets 0x994d0..0x993f8):
//   face 0 → x+1   face 1 → y+1   face 2 → z+1
//   face 3 → x−1   face 4 → y−1   face 5 → z−1
// Slab merge: place BMT0 onto existing BMT0 height<=0xf when
//   face==1 (YP) and existing is bottom slab (!(state&4)), or
//   face==4 (YN) and existing is top slab (state&4),
//   and FullHeightBlockVariant matches → same cell, full type.
bool GridData::GetAddingPosition(const GridDataTraceResult& tr, unsigned char blockType,
                                 int& outCellIndex, unsigned char& outFace,
                                 unsigned char* outType) {
    if (!tr.hit) return false;
    if (tr.blockType == 0x4c) return false;

    outFace = (unsigned char)tr.face;
    if (outType) *outType = blockType;

    int hitIdx = CoordToIndex(tr.cellX, tr.cellY, tr.cellZ);
    outCellIndex = hitIdx;

    // --- slab merge path (binary GetAddingPosition @ 0x992d2..) ---
    if (hitIdx >= 0 && hitIdx < (int)cellTypes.size() &&
        !materials.empty() && blockType < materials.size()) {
        unsigned char existType = cellTypes[hitIdx];
        const Material* placeMat = GetMaterial((int)blockType);
        const Material* existMat = GetMaterial((int)existType);
        // Binary: place BMT==0 && exist BMT==0 && exist height <= 0xf
        if (placeMat && existMat &&
            placeMat->prop01() == 0 && existMat->prop01() == 0 &&
            existMat->height() <= 0x0f) {
            unsigned short est = (hitIdx < (int)cellStates.size()) ? cellStates[hitIdx] : 0;
            bool mergeFace = false;
            if (tr.face == 1) {
                // YP: top of bottom slab
                if ((est & 4) == 0) mergeFace = true;
            } else if (tr.face == 4) {
                // YN: bottom of top slab
                if ((est & 4) != 0) mergeFace = true;
            }
            if (mergeFace) {
                unsigned char fullPlace = 0, fullExist = 0;
                if (FullHeightBlockVariant(blockType, &fullPlace) &&
                    FullHeightBlockVariant(existType, &fullExist) &&
                    fullPlace == fullExist) {
                    if (outType) *outType = fullPlace;
                    outCellIndex = hitIdx;
                    return true;
                }
            }
        }
    }

    // Binary / kiloblocks GetAddingPosition: upright log → lying variant when
    // placing against a side face (XP/XN/ZP/ZN). Types are fixed aliases in
    // blocks.txt (S-Index -1, not in palette) for EXPS world compatibility:
    //   4  Oak Wood   + side → 42 Lying Oak Wood   (UVR=7)
    //   16 Birch Wood + side → 43 Lying Birch Wood (UVR=7)
    // YP/YN keep upright 4/16. Remap applies to the type written into the
    // neighbour cell (outType), before face step.
    {
        const int face = tr.face;
        const bool side = (face == 0 || face == 2 || face == 3 || face == 5);
        if (side && outType) {
            if (blockType == 4)
                *outType = 42;       // 0x2a
            else if (blockType == 16)
                *outType = 43;      // 0x2b
        }
    }

    // Binary face → neighbour (jumptable verified via rizin @ 0x99320)
    int x = tr.cellX, y = tr.cellY, z = tr.cellZ;
    switch (tr.face) {
        case 0: x++; break; // XP
        case 1: y++; break; // YP
        case 2: z++; break; // ZP
        case 3: x--; break; // XN
        case 4: y--; break; // YN
        case 5: z--; break; // ZN
        default: break;
    }
    // Resident window can extend past the logical world (e.g. 128³ + Far DD).
    // CoordToIndex succeeds there, but placement must stay inside EXPS min/max.
    if (logicalMaxX_ > logicalMinX_) {
        if (x < logicalMinX_ || x >= logicalMaxX_ ||
            z < logicalMinZ_ || z >= logicalMaxZ_)
            return false;
    }
    if (logicalMaxY_ > logicalMinY_) {
        if (y < logicalMinY_ || y >= logicalMaxY_)
            return false;
    }
    outCellIndex = CoordToIndex(x, y, z);
    return outCellIndex >= 0;
}

bool GridData::IsPossibleToAdd(const GridDataTraceResult& tr, unsigned char blockType, int /*flags*/,
                               const Vector* playerPos, const Vector* playerSize,
                               const Vector* playerLook) {
    int idx = -1; unsigned char face = 0; unsigned char placeType = blockType;
    if (!GetAddingPosition(tr, blockType, idx, face, &placeType)) return false;
    if (idx < 0 || idx >= (int)cellTypes.size()) return false;

    // Binary / kiloblocks IsPossibleToAdd for BMT==3 (ladder):
    //   • reject YP(1) / YN(4) — ladders only attach to side faces
    //   • hit cell must be solid (Col≠0)
    //   • support meshType must be BMT 0 (solid/slab) or BMT 6 (stairs)
    //     — not fence/torch/door/plant/… (those made ladders float / mesh wrong)
    if (!materials.empty() && blockType < materials.size() &&
        materials[blockType].prop01() == 3) {
        if (tr.face == 1 || tr.face == 4)
            return false;
        int hitIdx = CoordToIndex(tr.cellX, tr.cellY, tr.cellZ);
        if (hitIdx < 0 || hitIdx >= (int)cellTypes.size())
            return false;
        const Material* hm = GetMaterial((int)cellTypes[hitIdx]);
        if (!hm || !hm->col())
            return false;
        uint8_t hbmt = hm->prop01();
        if (hbmt != 0 && hbmt != 6)
            return false;
    }

    // Destination empty / liquid, OR same-cell slab merge (placeType is full variant).
    {
        unsigned char dt = cellTypes[idx];
        unsigned short st = (idx < (int)cellStates.size()) ? cellStates[idx] : 0;
        // Waterlogged solids (type≠0 + liquid bits) are replaceable like pure liquid
        bool liquid = HasLiquidState(st);
        bool empty = (dt == 0 && !liquid);
        bool slabMerge = (placeType != blockType);
        if (!empty && !liquid && !slabMerge) return false;
    }

    // Entity list walk @ 0x99630 — reject when the *actual collision AABBs* of
    // the would-be block intersect the player body.
    // History:
    //   • full unit-cube → false reject for thin BMT 5/6/7/9/10 (player in cell
    //     but not on the post/door panel)
    //   • Col/BMT0-only skip → those BMT placed into the player; next Move /
    //     FindSupportY treated the new solid as ground and teleported feet up
    // Fix: provisional ConfigureState + GetCellCollisionBoxArray on a temporary
    // cell write (no SetCell side-effects). Col=0 → no body boxes → never reject.
    if (playerPos && playerSize) {
        const Material* pm = (placeType < materials.size()) ? &materials[placeType] : nullptr;
        if (pm && pm->col()) {
            Vector look(0, 0, 1);
            if (playerLook) {
                look = *playerLook;
            } else {
                // Same face→look fallback as PlaceBlock when playerLook absent.
                switch (tr.face) {
                    case 0: look = Vector( 1.f, 0, 0); break;
                    case 3: look = Vector(-1.f, 0, 0); break;
                    case 2: look = Vector( 0, 0, 1.f); break;
                    case 5: look = Vector( 0, 0,-1.f); break;
                    case 1: look = Vector( 0, 1.f, 0); break;
                    case 4: look = Vector( 0,-1.f, 0); break;
                    default: break;
                }
            }
            unsigned short st = 0;
            if (placeType == blockType)
                st = ConfigureState(tr, placeType, look);
            // else slab-merge → full block, state 0

            unsigned char savedT = cellTypes[idx];
            unsigned short savedS = (idx < (int)cellStates.size()) ? cellStates[idx] : 0;
            cellTypes[idx] = placeType;
            if (idx < (int)cellStates.size())
                cellStates[idx] = st;

            CellAabb boxes[16];
            int n = GetCellCollisionBoxArray(idx, boxes, 16);

            cellTypes[idx] = savedT;
            if (idx < (int)cellStates.size())
                cellStates[idx] = savedS;

            float hw = playerSize->x * 0.5f;
            float hd = playerSize->z * 0.5f;
            float px0 = playerPos->x - hw;
            float px1 = playerPos->x + hw;
            float py0 = playerPos->y;
            float py1 = playerPos->y + playerSize->y;
            float pz0 = playerPos->z - hd;
            float pz1 = playerPos->z + hd;
            for (int i = 0; i < n; ++i) {
                bool overlap = !(px1 <= boxes[i].mn.x || px0 >= boxes[i].mx.x ||
                                 py1 <= boxes[i].mn.y || py0 >= boxes[i].mx.y ||
                                 pz1 <= boxes[i].mn.z || pz0 >= boxes[i].mx.z);
                if (overlap) return false;
            }
        }
    }
    return true;
}

unsigned char GridData::MtlSelIndexToCell(int selIndex) const {
    // 0x98ed0: scan materials[0..count), compare int16 at +0x20 with selIndex; return type index
    if (materials.empty()) return 0;
    for (int i = 0; i < (int)materials.size(); ++i) {
        if (materials[i].selIndex() == (int16_t)selIndex)
            return (unsigned char)i;
    }
    return 0;
}

int GridData::CellToMtlSelIndex(unsigned char cellType) const {
    // 0x98f10: materials[cell].+0x20 as int16
    if (cellType >= materials.size()) return -1;
    return (int)materials[cellType].selIndex();
}

// ConfigureState (0x997f0, 765 B) — orientation / state bit computation
// Material table at +0xe8, stride 34 (type*32+type*2).
// Orientation from dominant look-vector axis:
//   state 0/1/2/3 based on |look.x| vs |look.z| and signs; bit 0x04 for variants.
// Special material property bytes at +0x01,+0x05,+0x08 drive liquid/slab paths.
// GetDirectionMarker, SetLiquidState, FullHeightBlockVariant called for specials.
// SetLiquidState @ 0x99720 — merge liquid bits into outState when target
// material has FTW (+0x1c) != 0 and source state carries 0x3FC0.
// Called from ConfigureState / ConfigureAirState. World cells stay type 0;
// this only builds the state word (type write is caller's job → 0 for liquids).
static void SetLiquidStateMerge(GridData& g, unsigned char dstType, unsigned short& outState,
                                unsigned char srcType, unsigned short srcState) {
    // kiloblocks SetLiquidState: flowFlags (FTW) gates waterlog into destination mat
    if (g.materials.empty() || dstType >= g.materials.size()) return;
    const Material& mat = g.materials[dstType];
    if (mat.flowFlags() == 0) return;
    if ((srcState & 0x3fc0) == 0) return;
    int level = (int)((srcState & 0x1c00) >> 10);
    int matLvl = (int)mat.raw[0x04]; // waterLevel companion
    if ((unsigned)matLvl < (unsigned)level) {
        int a = GridData::MinWaterHeight(mat.raw[0x01], mat.raw[0x03], outState);
        int b = 0;
        if (srcType < g.materials.size())
            b = GridData::MinWaterHeight(g.materials[srcType].raw[0x01],
                                         g.materials[srcType].raw[0x03], srcState);
        if (b < a) return;
    }
    outState = (unsigned short)(outState | (srcState & 0x3fc0));
}

// kiloblocks GridDataWater LavaBurns — types destroyed by lava (leave pure liquid)
bool GridData::LavaBurns(unsigned char type) {
    switch (type) {
    case 10: case 13: case 14: case 20: case 26: case 27: case 29: case 37:
    case 76: case 77: case 85: case 119: case 120: case 121:
        return true;
    default:
        return false;
    }
}

void GridData::MergeLiquidFromCell(unsigned char placeType, unsigned short& outState,
                                   int cellIndex) const {
    if (cellIndex < 0 || cellIndex >= (int)cellTypes.size()) return;
    unsigned char srcType = cellTypes[cellIndex];
    unsigned short srcState = (cellIndex < (int)cellStates.size()) ? cellStates[cellIndex] : 0;
    SetLiquidStateMerge(*const_cast<GridData*>(this), placeType, outState, srcType, srcState);
    // Force: fluid dest + place FTW → keep liquid (lone source must not vanish)
    if (HasLiquidState(srcState) && !materials.empty() && placeType < materials.size()
        && materials[placeType].flowFlags() != 0 && !HasLiquidState(outState)) {
        outState = (unsigned short)(outState | (srcState & STATE_LIQUID_ANY));
    }
}

void GridData::ScheduleLiquidAfterPlace(int wx, int wy, int wz, unsigned short state) {
    if (!HasLiquidState(state)) return;
    int lvl = LiquidLevel(state);
    if (IsWaterFluidState(state))
        SpreadWater(wx, wy, wz, lvl);
    else if (IsLavaFluidState(state))
        SpreadLava(wx, wy, wz, lvl);
    int idx = CoordToIndex(wx, wy, wz);
    if (idx >= 0 && idx < (int)cellStates.size()) {
        SetState(idx, (unsigned short)(cellStates[idx] | STATE_BIT_4000));
        // Next water deadline starts scan here so the new liquid is not stuck
        // behind a long ocean of dirty cells at lower indices.
        waterScanCursor_ = idx;
    }
}

void GridData::ScheduleAllLiquidsDirty() {
    // Worldgen / ELW1 load write liquid states without 0x4000. Without this,
    // lava (and still water) never enters UpdateOneWaterState and never flows.
    if (cellStates.empty()) return;
    const size_t n = cellStates.size();
    for (size_t i = 0; i < n; ++i) {
        unsigned short s = cellStates[i];
        if ((s & STATE_LIQUID_ANY) == 0) continue;
        if (s & STATE_BIT_4000) continue;
        SetState((int)i, (unsigned short)(s | STATE_BIT_4000));
    }
}

// Binary facing from look: argmin of {look.x, look.z, -look.x, -look.z}
// → local_12 in {1, 2, 3, 0} respectively (ConfigureState @ 0x997f0 else-branch).
static unsigned short BinaryLookFacingXZ(float lx, float lz) {
    unsigned short face = 1;
    float best = lx;
    if (lz < best) { best = lz; face = 2; }
    if (-lx < best) { best = -lx; face = 3; }
    if (-lz < best) { face = 0; }
    return face;
}

// GetDirectionMarker @ 0x99060 — binary face enum 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN.
// Returns marker codes consumed by ConfigureState (1/4 for slab bit, 0/2/3/5 stairs).
static int BinaryGetDirectionMarker(const GridDataTraceResult& tr,
                                    const Material& mat, const Vector& lookDir) {
    uint8_t bmt = mat.prop01();
    // Binary: if BMT==0 && height>0xf → -1; elif BMT not in {0,6,10,7} → -1
    if (bmt == 0) {
        if (mat.height() > 0x0f) return -1;
        // pdg: hitY < cellY+eps → (face!=4)*3+1 ; else (face==1)*3+1
        float cellY = (float)tr.cellY;
        if (tr.hitPos.y < cellY + 0.5f)
            return (tr.face != 4) ? 4 : 1; // YN(4)→1 else 4
        return (tr.face == 1) ? 4 : 1;     // YP(1)→4 else 1
    }
    if (bmt == 6 || bmt == 10) {
        // Same Y half / face tests as BMT0
        float cellY = (float)tr.cellY;
        if (tr.hitPos.y < cellY + 0.5f)
            return (tr.face != 4) ? 4 : 1;
        return (tr.face == 1) ? 4 : 1;
    }
    if (bmt == 7) {
        // kiloblocks GetDirectionMarker for MESH_DOOR:
        //   half-cell hit XZ + viewDir pick a cardinal u∈{0,2,3,5}, then
        //   return the face-pair used for hinge side (bit4 in ConfigureState).
        // Returning bare tr.face made markerMatch almost never true for one
        // hinge side → doors only ever opened one way.
        const float hx = tr.hitPos.x;
        const float hz = tr.hitPos.z;
        const float cx = (float)tr.cellX;
        const float cz = (float)tr.cellZ;
        const bool lowZ = hz < cz + 0.5f;
        const bool lowX = hx < cx + 0.5f;
        const float vx = lookDir.x, vz = lookDir.z;
        int u = lowZ ? 5 : 2;
        float mn = vx;
        if (vz < vx) {
            u = lowX ? 3 : 0;
            mn = vz;
        }
        if (-vx < mn) {
            u = lowZ ? 5 : 2;
            mn = -vx;
        }
        if (-vz < mn)
            u = lowX ? 3 : 0;
        // Face-pair: which side of the hit face the cursor prefers
        switch (u) {
            case 0: return (tr.face == 0) ? 3 : 0;
            case 3: return (tr.face == 3) ? 0 : 3;
            case 2: return (tr.face == 2) ? 5 : 2;
            case 5: return (tr.face == 5) ? 2 : 5;
            default: return u;
        }
    }
    return -1;
}

unsigned short GridData::ConfigureState(const GridDataTraceResult& tr,
                                        unsigned char blockType,
                                        const Vector& lookDir) {
    // Binary ConfigureState @ 0x997f0 (ghidra). UVR = mat[+0x08].
    // Branch:
    //   if (UVR==0 && BMT∉{6,7,10}) → face/trapdoor path; slab bit4 if marker==1
    //   else → look-based facing 0..3 (UVR≠0 or stairs/door-ish BMT 6/7/10)
    unsigned short state = 0;
    if (materials.empty() || blockType >= materials.size())
        return state;
    const Material& mat = materials[blockType];
    const uint8_t bmt = mat.prop01();
    const uint8_t uvr = mat.uvr();
    const int marker = BinaryGetDirectionMarker(tr, mat, lookDir);
    const int face = tr.face; // 0..5 project enum

    // --- Initial face bits for BMT 8 / 2 / 3 (torch / ladder / similar) ---
    if (bmt == 8 || bmt == 2) {
        if (face >= 0 && face < 6)
            state = (unsigned short)(state | (unsigned)face);
        else
            state = (unsigned short)(state | 1);
    } else if (bmt == 3) {
        if (face >= 0 && face <= 5)
            state = (unsigned short)(state | (unsigned)face);
        else
            state = (unsigned short)(state | 1);
    }

    const bool useLookFacing =
        (uvr != 0) || (bmt == 6) || (bmt == 7) || (bmt == 10);

    if (!useLookFacing) {
        // UVR==0 and not BMT 6/7/10
        if (bmt == 9) {
            // Gate: ONLY bit0 = axis (0 posts on ±X / 1 posts on ±Z).
            // Never write bit1/bit2 here — those are open state (ActivateCell).
            // kiloblocks ConfigureState gate branch:
            float lx = lookDir.x, lz = lookDir.z;
            float mn = (lz < lx) ? lz : lx;
            unsigned short axis = (lz >= lx) ? 1 : 0;
            if (-lx < mn) { axis = 1; mn = -lx; }
            if (-lz < mn) axis = 0;
            state = axis; // bit0 only
        }
        // Slab / partial BMT0: marker==1 → state |= 4
        if (marker == 1 && bmt == 0 && mat.height() <= 0x0f && mat.height() != 0 &&
            FullHeightBlockVariant(blockType, nullptr)) {
            state = (unsigned short)(state | 4);
        }
    } else {
        // UVR≠0 OR BMT∈{6,7,10}: encode horizontal facing from player look
        float lx = lookDir.x, lz = lookDir.z;

        if (bmt == 7) {
            // kiloblocks ConfigureState door branch (rotate path):
            //   st = argmin{lx,lz,-lx,-lz} → {1,2,3,0}
            //   hinge (bit4) iff marker equals the face code tied to that pick:
            //     st1→marker==2, st2→3, st3→5, st0→0
            // Special materials 0x90/0x91 (if present) use face→state 8..11.
            unsigned short st = 1;
            bool hinge = false;
            float mn = lx;
            if (lz < lx) {
                hinge = (marker == 3);
                st = 2;
                mn = lz;
            } else {
                hinge = (marker == 2);
            }
            if (-lx < mn) {
                hinge = (marker == 5);
                st = 3;
                mn = -lx;
            }
            if (-lz < mn) {
                hinge = (marker == 0);
                st = 0;
            }
            // Face-placed door variants (kiloblocks 0x90/0x91) if type matches
            if (blockType == 0x90 || blockType == 0x91) {
                switch (face) {
                    case 2: st = 9; break;
                    case 0: st = 8; break;
                    case 3: st = 10; break;
                    case 5: st = 11; break;
                    default: break;
                }
            } else {
                // EXPS / mesh kDoorFaceBin: raw kiloblocks look→st puts the panel on the
                // FAR face from the player. Rotate facing 180° so the closed panel sits
                // on the near face (toward the player).
                // Hinge bit is computed against the *pre*-rotate facing codes; after a
                // 180° facing flip left/right is inverted unless hinge is flipped too
                // (place near right → open right, not left).
                st = (unsigned short)((st + 2) & 3);
                if (!hinge)
                    st = (unsigned short)(st | 4);
            }
            state = st;
        } else {
            // BinaryLookFacingXZ matches EXPS file encoding for raw state.
            // Mesh for stairs/trapdoor decodes with (st+2)&3; UVR table uses st&3
            // as in binary — write (look+2)&3 for BMT6/10 and UVR≠0.
            state = BinaryLookFacingXZ(lx, lz);
            if (bmt == 6 || bmt == 10 || (bmt == 0 && uvr != 0))
                state = (unsigned short)((state + 2) & 3);

            if (bmt == 10) {
                if (marker == 1)
                    state = (unsigned short)(state | 4);
            } else if (bmt == 6) {
                if (marker == 1)
                    state = (unsigned short)(state | 4);
            }
            // UVR-only BMT0 (furnace/log): state lower bits = facing
            if (bmt == 0 && marker == 1 && mat.height() <= 0x0f && mat.height() != 0 &&
                FullHeightBlockVariant(blockType, nullptr)) {
                state = (unsigned short)(state | 4);
            }
        }
    }
    return state;
}

bool GridData::PlaceBlock(const GridDataTraceResult& tr, unsigned char blockType,
                          const Vector* playerPos, const Vector* playerSize,
                          const Vector* playerLook) {
    if (!IsPossibleToAdd(tr, blockType, 0, playerPos, playerSize, playerLook)) return false;
    int idx = -1; unsigned char face = 0; unsigned char placeType = blockType;
    GetAddingPosition(tr, blockType, idx, face, &placeType);
    int lx = 0, ly = 0, lz = 0;
    IndexToWorldImpl(*this, idx, lx, ly, lz);
    // Binary ConfigureState uses EntityPlayer look vector, not hit-face normal.
    // Face enum: 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN (fallback only when look absent).
    Vector look(0, 0, 1);
    if (playerLook) {
        look = *playerLook;
    } else {
        if (face == 0) look = Vector(1.f, 0, 0);
        else if (face == 3) look = Vector(-1.f, 0, 0);
        else if (face == 2) look = Vector(0, 0, 1.f);
        else if (face == 5) look = Vector(0, 0, -1.f);
        else if (face == 1) look = Vector(0, 1.f, 0);
        else if (face == 4) look = Vector(0, -1.f, 0);
    }

    // Slab merge → full type (no upper bit; full height block).
    bool slabMerge = (placeType != blockType);
    unsigned short state = 0;
    if (slabMerge) {
        state = 0;
    } else {
        state = ConfigureState(tr, placeType, look);
    }

    // World liquid is type 0 + state bits.
    // Binary AddOrDeleteBlock @ 0x5d1f7: if (placeType == 5) { type=0; state=0xc3c0; }
    // Material index 5 is labeled "Water" in blocks.txt but the place path writes
    // LAVA_SOURCE_STATE (confirmed disasm). Water sources come from worldgen (0xe000)
    // and ActivateCell type 70 (ice → water).
    unsigned char writeType = placeType;
    if (placeType == 5) {
        writeType = 0;
        state = (unsigned short)(LAVA_SOURCE_STATE | STATE_BIT_4000);
    } else {
        // SetLiquidState merge from destination cell (binary end of ConfigureState)
        if (idx >= 0)
            MergeLiquidFromCell(placeType, state, idx);
        // LavaBurns on place into lava: solid never persists, only pure lava remains
        if (IsLavaFluidState(state) && LavaBurns(writeType)) {
            writeType = 0;
            state = (unsigned short)((state & STATE_LIQUID_ANY) | 0xC000 | STATE_BIT_4000);
        }
    }
    int wx = lx, wy = ly, wz = lz; // already world from IndexToWorld
    SetCell(wx, wy, wz, writeType, state);
    if (placeType == 5 || HasLiquidState(state))
        ScheduleLiquidAfterPlace(wx, wy, wz, state);
    // Binary: place at target cell. SELF-MADE: schedule stepwise SAU fall if unsupported.
    ScheduleSauCheck(wx, wy, wz);
    return true;
}

// ConfigureAirState @ 0x99af0
void GridData::ConfigureAirState(int cellIndex, unsigned short& outState) {
    outState = 0;
    if (cellIndex < 0 || cellIndex >= (int)cellTypes.size()) {
        outState = 0xC000;
        return;
    }
    unsigned char srcType = cellTypes[cellIndex];
    unsigned short srcState = (cellIndex < (int)cellStates.size()) ? cellStates[cellIndex] : 0;
    // SetLiquidState(dstType=0, …) may OR fluid bits if air row FTW allows
    SetLiquidStateMerge(*this, 0, outState, srcType, srcState);
    outState = (unsigned short)(outState | 0xC000);
}

bool GridData::BreakBlock(const GridDataTraceResult& tr) {
    if (!tr.hit) return false;
    int idx = CoordToIndex(tr.cellX, tr.cellY, tr.cellZ);
    // Pure liquid (type 0 + fluid state): not breakable as a block — ray already
    // skips it; guard if hit somehow lands here.
    // Pure liquid (type 0 + fluid): not breakable. Waterlogged solids break and
    // ConfigureAirState keeps residual liquid in the air cell.
    if (idx >= 0 && idx < (int)cellStates.size() && HasLiquidState(cellStates[idx]) &&
        idx < (int)cellTypes.size() && cellTypes[idx] == 0)
        return false;
    // Binary: ConfigureAirState → type 0 + state (liquid bits | 0xC000)
    unsigned short airSt = 0;
    ConfigureAirState(idx, airSt);
    SetCell(tr.cellX, tr.cellY, tr.cellZ, 0, airSt);
    // SELF-MADE: block above may be SAU and lose support
    ScheduleSauCheck(tr.cellX, tr.cellY + 1, tr.cellZ);
    return true;
}

// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// Material table — InitMaterials @ 0x98720, LoadMaterials @ 0x987d0
// Source: assets/scenes/blocks.txt (text, # comments, GetLine parse)
// ---------------------------------------------------------------------------
bool GridData::InitMaterials() {
    materials.clear();
    materials.resize(256);
    for (int i = 0; i < 256; ++i)
        materials[i].initDefault(i);
    materialCount = 256;
    return true;
}

bool GridData::LoadMaterials(const char* path) {
    // GridData::LoadMaterials @ 0x987d0 — exact column map from Ghidra decomp.
    if (materials.empty()) InitMaterials();
    std::string text;
    if (!Assets::ReadText(path, text)) {
        FILE* fp = std::fopen(path, "r");
        if (!fp) return false;
        char buf[1024];
        while (std::fgets(buf, sizeof(buf), fp)) text += buf;
        std::fclose(fp);
    }
    // Strip UTF-8 BOM once at file start (binary checks first 3 bytes).
    size_t off = 0;
    if (text.size() >= 3 &&
        (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF) {
        off = 3;
    }
    std::istringstream in(text.substr(off));
    std::string line;
    int loaded = 0;
    int maxSel = 0;
    while (std::getline(in, line)) {
        const char* p = line.c_str();
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#' || *p == '\0' || *p == '\n' || *p == '\r') continue;
        if (std::strstr(p, "Index") && std::strstr(p, "Uxp")) continue;

        // 29 fields — binary ParseString requires iVar5 == 0x1d.
        int idx = -1, sIndex = -1;
        int uxp = 0, vxp = 0, uyp = 0, vyp = 0, uzp = 0, vzp = 0;
        int uxn = 0, vxn = 0, uyn = 0, vyn = 0, uzn = 0, vzn = 0;
        int bh = 0, bmt = 0, mbi = 0, sau = 0, col = 0, allv = 0, uvr = 0;
        int xt = 0, yt = 0, zt = 0, w = 0, h = 0, l = 0, ftl = 0, ftw = 0;
        int n = std::sscanf(p,
            "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d",
            &idx, &sIndex,
            &uxp, &vxp, &uyp, &vyp, &uzp, &vzp, &uxn, &vxn, &uyn, &vyn, &uzn, &vzn,
            &bh, &bmt, &mbi, &sau, &col, &allv, &uvr, &xt, &yt, &zt, &w, &h, &l, &ftl, &ftw);
        if (n < 29 || idx < 0 || idx >= (int)materials.size()) continue;

        Material& m = materials[idx];
        m.initDefault(idx);

        // --- BMT / BH gating (exact control flow from decomp) ---
        // if ((BMT < 2) || (BMT == 4)) {
        //   if (BMT == 0) goto clamp_BH;
        //   else BH=0, d8=0;          // BMT 1 or 4
        // } else {
        //   if (BMT in {2,3,5,6,7,8,9,10}) BH=0, d8=0;
        //   else { BMT = 0; goto clamp_BH; }
        // }
        // clamp_BH: if BH in [1,16] d8=BH; else BH=d8=0x10
        uint8_t d8 = 0;
        if ((bmt < 2) || (bmt == 4)) {
            if (bmt == 0) {
                if ((unsigned)(bh - 1) < 0x10u) {
                    d8 = (uint8_t)bh;
                } else {
                    bh = 0x10;
                    d8 = 0x10;
                }
            } else {
                // BMT == 1 or 4
                bh = 0;
                d8 = 0;
            }
        } else if (bmt == 2 || bmt == 3 || bmt == 5 || bmt == 6 || bmt == 7 ||
                   bmt == 8 || bmt == 9 || bmt == 10) {
            bh = 0;
            d8 = 0;
        } else {
            // invalid BMT → force solid class 0 + clamp BH
            bmt = 0;
            if ((unsigned)(bh - 1) < 0x10u) {
                d8 = (uint8_t)bh;
            } else {
                bh = 0x10;
                d8 = 0x10;
            }
        }

        // MBI clamp 0..6
        if ((unsigned)mbi >= 7u) mbi = 0;

        m.raw[0x00] = d8;
        m.raw[0x01] = (uint8_t)bmt;           // class
        m.raw[0x02] = (uint8_t)mbi;
        m.raw[0x03] = 0;                      // may be filled by post-process
        m.raw[0x05] = (sau != 0) ? 1 : 0;
        m.raw[0x06] = (col != 0) ? 1 : 0;
        m.raw[0x07] = (allv != 0) ? 1 : 0;
        m.raw[0x08] = (uint8_t)(uvr & 0xff);
        m.raw[0x09] = (uint8_t)(xt & 0xff);
        m.raw[0x0a] = (uint8_t)(yt & 0xff);
        m.raw[0x0b] = (uint8_t)(zt & 0xff);

        // UV: XP YP ZP XN YN ZN
        m.raw[0x0c] = (uint8_t)(uxp & 0xff);
        m.raw[0x0d] = (uint8_t)(uyp & 0xff);
        m.raw[0x0e] = (uint8_t)(uzp & 0xff);
        m.raw[0x0f] = (uint8_t)(uxn & 0xff);
        m.raw[0x10] = (uint8_t)(uyn & 0xff);
        m.raw[0x11] = (uint8_t)(uzn & 0xff);
        m.raw[0x12] = (uint8_t)(vxp & 0xff);
        m.raw[0x13] = (uint8_t)(vyp & 0xff);
        m.raw[0x14] = (uint8_t)(vzp & 0xff);
        m.raw[0x15] = (uint8_t)(vxn & 0xff);
        m.raw[0x16] = (uint8_t)(vyn & 0xff);
        m.raw[0x17] = (uint8_t)(vzn & 0xff);

        // W/H clamp 0..16
        if (w < 0) w = 0; else if (w > 0x10) w = 0x10;
        if (h < 0) h = 0; else if (h > 0x10) h = 0x10;
        m.raw[0x18] = (uint8_t)w;
        m.raw[0x19] = (uint8_t)h;
        m.raw[0x1a] = (uint8_t)(l & 0xff);
        m.raw[0x1b] = (uint8_t)(ftl & 0xff);  // FTL — FlowXP / default
        m.raw[0x1c] = (uint8_t)(ftw & 0xff);  // FTW — FlowXN
        // Expand into Y/Z slots so IsFlowAllowed(FlowYN/YP/ZP) sees non-zero
        // (blocks.txt only has two columns; +0x20 is S-Index — leave untouched)
        {
            uint8_t f = m.raw[0x1b] ? m.raw[0x1b] : m.raw[0x1c];
            m.raw[0x1d] = f; // FlowYP
            m.raw[0x1e] = f; // FlowYN  — vertical fall
            m.raw[0x1f] = f; // FlowZP
        }

        // S-Index → +0x20; out of range → 0xffff
        if (sIndex < 0 || sIndex >= (int)materials.size()) {
            m.raw[0x20] = 0xff;
            m.raw[0x21] = 0xff;
        } else {
            int16_t si = (int16_t)sIndex;
            m.raw[0x20] = (uint8_t)(si & 0xff);
            m.raw[0x21] = (uint8_t)((si >> 8) & 0xff);
            if (sIndex + 1 > maxSel) maxSel = sIndex + 1;
        }

        // Post-process by class (+0x01) — drives waterBase / companion
        uint8_t cls = m.raw[0x01];
        if (cls == 0) {
            uint8_t ht = m.raw[0x00];
            if (ht < 0x0e) {
                m.raw[0x03] = ht;
                m.raw[0x04] = (uint8_t)(((0x10 - (unsigned)ht) >> 1) - 1);
            }
        } else if (cls == 6) {
            m.raw[0x03] = 8;
            m.raw[0x04] = 3;
        } else if (cls == 10) {
            m.raw[0x03] = 2;
            m.raw[0x04] = 6;
        }

        ++loaded;
    }
    maxSelIndex_ = maxSel > 0 ? maxSel : 0;
    return loaded > 0;
}

const Material* GridData::GetMaterial(int type) const {
    if (type < 0 || type >= (int)materials.size()) return nullptr;
    return &materials[type];
}

// ---------------------------------------------------------------------------
// IsFlowAllowed* recovery (all six directions share the same core):
//
//   mat = materials[types[cellIndex]]          // +0xe8 stride 34
//   perm = mat[+0x1b + FlowType]               // direction-specific permission byte
//
//   if (perm & 0x01) {
//     if (perm & 0x08) { /* special prop01 paths (0,6,7,0x0a) → 0 or 0x0f */ }
//     else return 0x0f;                        // fully allowed
//   } else {
//     if (perm & 0x02) return 0;               // Y axes: inverted logic via sbb/not
//     if (perm & 0x04) {
//       // XP/XN/ZP/ZN: return (state&3)==3 ? 0x0f : 0
//       // YP/YN: different — if !(perm&2) result via sbb
//     }
//     return 0;
//   }
//
// Without the binary material table, we approximate permission from type:
//   air(0)/water(5)/glass(11)/leaves/torch → allow (0x0f)
//   solid cubes → block (0)
// Full material+0x1b table load remains open.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// IsFlowAllowed — kiloblocks GridDataFlow SideFlow (water uses FTW/flowFlags).
// Returns open mask (0xff full / partial nibble) or 0. Callers use bitwise &.
// ---------------------------------------------------------------------------
namespace {
// Face coverage: 0 = closed, 0xff = open (kiloblocks tables)
const uint8_t kRoofZN[4] = {0, 255, 255, 255};
const uint8_t kRoofXN[4] = {255, 255, 255, 0};
const uint8_t kRoofZP[4] = {255, 255, 0, 255};
const uint8_t kRoofXP[4] = {255, 0, 255, 255};
const uint8_t kDoorZN[16] = {255, 255, 0, 255, 255, 255, 0, 255,
                             255, 0, 255, 255, 255, 255, 255, 0};
const uint8_t kDoorXN[16] = {255, 0, 255, 255, 255, 0, 255, 255,
                             0, 255, 255, 255, 255, 255, 0, 255};
const uint8_t kDoorZP[16] = {0, 255, 255, 255, 0, 255, 255, 255,
                             255, 255, 255, 0, 255, 0, 255, 255};
const uint8_t kDoorXP[16] = {255, 255, 255, 0, 255, 255, 255, 0,
                             255, 255, 0, 255, 0, 255, 255, 255};
const uint8_t kStairsZN[8] = {0, 192, 195, 3, 0, 48, 60, 12};
const uint8_t kStairsXN[8] = {3, 195, 192, 0, 12, 60, 48, 0};
const uint8_t kStairsZP[8] = {195, 192, 0, 3, 60, 48, 0, 12};
const uint8_t kStairsXP[8] = {3, 0, 192, 195, 12, 0, 48, 60};
const uint8_t kSlope149020[16] = {0, 225, 255, 135, 0, 120, 255, 30,
                                  0, 0, 255, 255, 0, 0, 0, 0};
const uint8_t kSlope149030[16] = {0, 0, 0, 0, 255, 255, 255, 255,
                                  135, 30, 120, 225, 0, 0, 0, 0};
const uint8_t kSlope149040[16] = {135, 255, 225, 0, 30, 255, 120, 0,
                                  0, 255, 255, 0, 0, 0, 0, 0};
const uint8_t kSlope149050[16] = {255, 225, 0, 135, 255, 120, 0, 30,
                                  255, 255, 0, 0, 0, 0, 0, 0};
const uint8_t kSlope149060[16] = {255, 255, 255, 255, 0, 0, 0, 0,
                                  135, 30, 120, 225, 0, 0, 0, 0};
const uint8_t kSlope149070[16] = {135, 0, 225, 255, 30, 0, 120, 255,
                                  255, 0, 0, 255, 0, 0, 0, 0};

// kiloblocks GridDataFlow::SideFlow — type selects flags byte:
//   FLOW_LIGHT (0) → lightFlags (FTL), FLOW_WATER (1) → flowFlags (FTW)
inline uint8_t SideFlowHoriz(const Material& m, uint16_t st, uint8_t f, int rotOpen,
                             const uint8_t* stairs, const uint8_t* door,
                             const uint8_t* roof, const uint8_t* slope) {
    if (f & 1) {
        if (!(f & 8)) return 0xff;
        switch (m.prop01()) { // BMT / meshType
        case 0: // block / slab
            if (m.height() <= 7) return 0xff;
            return (st & 4) ? (uint8_t)0x3c : (uint8_t)0xc3;
        case 6: return stairs[st & 7];
        case 7: return door[st & 0xf];
        case 10:
            if (!(st & 8)) return 0xff;
            return roof[st & 3];
        case 12: return slope[st & 0xf];
        default: return 0xff;
        }
    }
    if (f & 2) return 0xff;
    if (!(f & 4)) return 0;
    return ((st & 3) == rotOpen) ? (uint8_t)0xff : (uint8_t)0;
}

inline uint8_t SideFlowYP(const Material& m, uint16_t st, uint8_t f) {
    if (!(f & 1)) return (f & 2) ? 0xff : 0;
    if (!(f & 8)) return 0xff;
    switch (m.prop01()) {
    case 0:
    case 6: return (st & 4) ? (uint8_t)0 : (uint8_t)0xff;
    case 10:
        if (st & 8) return 0xff;
        return (st & 4) ? (uint8_t)0 : (uint8_t)0xff;
    case 12: return kSlope149060[st & 0xf];
    default: return 0xff;
    }
}

inline uint8_t SideFlowYN(const Material& m, uint16_t st, uint8_t f) {
    if (!(f & 1)) return (f & 2) ? 0xff : 0;
    if (!(f & 8)) return 0xff;
    switch (m.prop01()) {
    case 0:
    case 6: return (st & 4) ? (uint8_t)0xff : (uint8_t)0;
    case 10:
        if (st & 8) return 0xff;
        return (st & 4) ? (uint8_t)0xff : (uint8_t)0;
    case 12: return kSlope149030[st & 0xf];
    default: return 0xff;
    }
}

inline int FlowDispatch(const Material& mat, uint16_t st, uint8_t flags,
                        GridData::FlowType flow) {
    switch (flow) {
    case GridData::FlowXP:
        return (int)SideFlowHoriz(mat, st, flags, 3, kStairsXP, kDoorXP, kRoofXP, kSlope149070);
    case GridData::FlowXN:
        return (int)SideFlowHoriz(mat, st, flags, 1, kStairsXN, kDoorXN, kRoofXN, kSlope149040);
    case GridData::FlowZP:
        return (int)SideFlowHoriz(mat, st, flags, 0, kStairsZP, kDoorZP, kRoofZP, kSlope149050);
    case GridData::FlowZN:
        return (int)SideFlowHoriz(mat, st, flags, 2, kStairsZN, kDoorZN, kRoofZN, kSlope149020);
    case GridData::FlowYP:
        return (int)SideFlowYP(mat, st, flags);
    case GridData::FlowYN:
        return (int)SideFlowYN(mat, st, flags);
    default:
        return 0;
    }
}
} // namespace

int GridData::IsFlowAllowed(int cellIndex, FlowType flow) const {
    if (cellIndex < 0 || cellIndex >= (int)cellTypes.size()) return 0;
    unsigned char t = cellTypes[cellIndex];
    unsigned short st = (cellIndex < (int)cellStates.size()) ? cellStates[cellIndex] : 0;
    if (!materials.empty() && t < materials.size()) {
        const Material& mat = materials[t];
        return FlowDispatch(mat, st, mat.flowFlags(), flow); // FTW — liquids
    }
    if (t == 0 || t == 11) return 0xff;
    if (t == 10 || t == 20 || t == 17 || t == 18) return 0xff;
    if (t == 12 || t == 13 || t == 14) return 0xff;
    return 0;
}

int GridData::IsLightFlowAllowed(int cellIndex, FlowType flow) const {
    if (cellIndex < 0 || cellIndex >= (int)cellTypes.size()) return 0;
    unsigned char t = cellTypes[cellIndex];
    unsigned short st = (cellIndex < (int)cellStates.size()) ? cellStates[cellIndex] : 0;
    if (t == 0) return 0xff; // air / pure liquid cell — light always through
    if (!materials.empty() && t < materials.size()) {
        const Material& mat = materials[t];
        // lightFlags==0 → fully opaque (all faces closed) — matches kiloblocks
        return FlowDispatch(mat, st, mat.lightFlags(), flow); // FTL
    }
    // No materials table: conservative pass for known non-solids
    if (t == 11 || t == 10 || t == 20 || t == 17 || t == 18) return 0xff;
    if (t == 12 || t == 13 || t == 14) return 0xff;
    return 0;
}

// Material::MinWaterHeight @ 0x86b70 / MaxWaterHeight @ 0x86c70
// matProp03 = material byte +0x03 (base height)
// matProp01 = material byte +0x01 (class; 0x0a = special liquid)
// state bits: 0x04, 0x0c used for height variants
// ---------------------------------------------------------------------------
// Material::MinWaterHeight @ 0x86b70 — CONFIRMED from rz-ghidra pdg
int GridData::MinWaterHeight(unsigned char matProp01, unsigned char matProp03, unsigned short state) {
    if (matProp03 == 0) return 0;
    if (matProp01 == 0x0a) {
        // return -((state & 0xc) == 0) & 2;  → 2 if (state&0xc)==0 else 0
        return ((state & 0x0c) == 0) ? 2 : 0;
    }
    if (state & 0x04) return 0;
    return (int)matProp03;
}

// Material::MaxWaterHeight @ 0x86c70 — CONFIRMED from rz-ghidra pdg
int GridData::MaxWaterHeight(unsigned char matProp01, unsigned char matProp03, unsigned short state) {
    if (matProp03 == 0) return 0;
    if (matProp01 == 0x0a) {
        // (-((state&0xc)==0) & 2) + 0xe  → 0x10 or 0x0e
        return ((state & 0x0c) == 0) ? 0x10 : 0x0e;
    }
    // default 0x10; if (state & 4) then 0x10 - prop03
    if (state & 0x04) return 0x10 - (int)matProp03;
    return 0x10;
}

// ---------------------------------------------------------------------------
// UpdateWater — recovers UpdateWaterState @ 0xa1040 + SpreadWater @ 0x9f560
// + UpdateOneWaterState @ 0x9d390.
//
// CONFIRMED state encoding (from SpreadWater / UpdateOneWaterState disasm):
//   bits [10:12]  0x1c00  water level 0..7   (0 = source/full, 7 = nearly dry)
//   bit  0x2000           fluid-active flag
//   bit  0x4000           hierarchy / "needs process" (SpreadWater marks this)
//   bits 0x3fc0           fluid-related mask (empty test: (st&0x3fc0)==0)
//
// CONFIRMED SpreadWater receive gate:
//   materials[neighType].raw[0x1c] != 0
//   AND ( (neighState&0x3fc0)==0 && srcLevel < 7
//         OR (neighState&0x2000 && srcLevel < neighLevel) )
//
// CONFIRMED flow order in UpdateWaterState:
//   budget gate (+0x2d4/+0x2d8/+0x2dc) → iterate cells → UpdateOneWaterState
//   → SetCell / SpreadWater|SpreadLava for dirty results.
//
// Level model (Minecraft-classic style, matching 0..7 encoding):
//   Source placed by player: type=Water, level=0, fluid bit set.
//   Fall into empty below: always preferred; destination gets same level.
//   Horizontal: destination level = srcLevel+1 (if < 8); only into air or
//   higher-level fluid. Level 7 does not spread horizontally.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Liquid pipeline recovered from Ghidra:
//   UpdateWaterState @ 0xa1040 → UpdateOneWaterState → queue → Spread*/SetCell
//   SpreadWater @ 0x9f560 / SpreadLava — mark receive gates only (0x4000) + we
//   also enqueue SetCell for empty/higher so liquid advances in the same tick
//   (binary relies on dirty hierarchy revisiting cells; we flush equivalently).
// ---------------------------------------------------------------------------


// ---------------------------------------------------------------------------
// Liquid pipeline (Ghidra UpdateWaterState / UpdateOneWaterState / Spread*).
// Fix 2026-11-20: previous version exhausted maxSteps on Spread* so SetCell
// never flushed → no visible flow; full-volume scan + every source enqueued
// Spread every frame → multi-second hitches.
// ---------------------------------------------------------------------------

void GridData::QueueLiquidCmd(int x, int y, int z, unsigned char type, unsigned short state) {
    LiquidCmd c;
    c.x = x; c.y = y; c.z = z;
    c.type = type;
    c.state = state;
    liquidQueue_.push_back(c);
}

void GridData::FlushLiquidQueue(int& stepsLeft) {
    // PRIORITY: apply all SetCell first, then Spread*. Otherwise budget dies on
    // Spread and liquid never materializes (observed: no flow + lag).
    std::vector<LiquidCmd> spreads;
    spreads.reserve(liquidQueue_.size());
    size_t i = 0;
    while (i < liquidQueue_.size() && stepsLeft > 0) {
        LiquidCmd c = liquidQueue_[i++];
        if (c.type == 0xFE || c.type == 0xFF) {
            spreads.push_back(c);
            continue;
        }
        int idx = CoordToIndex(c.x, c.y, c.z);
        if (idx >= 0) {
            // Always apply — liquid level / fluid bits / clear must not be skipped.
            // (Previous 0x3fff mask ignored 0xC000 and could drop updates.)
            SetCell(c.x, c.y, c.z, c.type, c.state);
            --stepsLeft;
        }
    }
    // leftover unprocessed stay; clear processed+spreads handling
    liquidQueue_.clear();
    for (size_t s = 0; s < spreads.size() && stepsLeft > 0; ++s) {
        const LiquidCmd& c = spreads[s];
        if (c.type == 0xFE)
            SpreadWater(c.x, c.y, c.z, (int)c.state);
        else
            SpreadLava(c.x, c.y, c.z, (int)c.state);
        --stepsLeft;
    }
    // SetCells enqueued by Spread* — apply immediately within remaining budget
    if (!liquidQueue_.empty() && stepsLeft > 0) {
        std::vector<LiquidCmd> nested = std::move(liquidQueue_);
        liquidQueue_.clear();
        for (size_t n = 0; n < nested.size() && stepsLeft > 0; ++n) {
            const LiquidCmd& c = nested[n];
            if (c.type == 0xFE || c.type == 0xFF) {
                liquidQueue_.push_back(c); // defer further spreads to next tick
                continue;
            }
            int idx = CoordToIndex(c.x, c.y, c.z);
            if (idx < 0) continue;
            unsigned char ot = cellTypes[idx];
            unsigned short os = cellStates[idx];
            if (ot != c.type || ((os ^ c.state) & 0x3fff) != 0) {
                SetCell(c.x, c.y, c.z, c.type, c.state);
                --stepsLeft;
            }
        }
    }
}


// ---------------------------------------------------------------------------
// Liquid pipeline — faithful to binary UpdateWaterState / SpreadWater /
// GetWaterBlockHeight / GetWaterFlowDirection / FindFlow (Ghidra + kiloblocks).
// World liquid = type 0 + state bits. Type 5 is NOT a world liquid carrier.
// ---------------------------------------------------------------------------

bool GridData::WaterThresholdTest(int fromIdx, int toIdx, int levelHint) const {
    // kiloblocks: if (level <= mt.waterLevel) return true;
    // else MinWaterHeight(to) <= MinWaterHeight(from)
    if (fromIdx < 0 || toIdx < 0) return true;
    if (fromIdx >= (int)cellTypes.size() || toIdx >= (int)cellTypes.size()) return true;
    if (materials.empty()) return true;
    unsigned char tTo = cellTypes[toIdx];
    unsigned char tFrom = cellTypes[fromIdx];
    if (tTo >= materials.size() || tFrom >= materials.size()) return true;
    const Material& mTo = materials[tTo];
    const Material& mFrom = materials[tFrom];
    int waterLevel = (int)mTo.raw[4];
    if (levelHint <= waterLevel) return true;
    unsigned short stTo = cellStates[toIdx];
    unsigned short stFrom = cellStates[fromIdx];
    int hTo = MinWaterHeight(mTo.raw[1], mTo.raw[3], stTo);
    int hFrom = MinWaterHeight(mFrom.raw[1], mFrom.raw[3], stFrom);
    return hTo <= hFrom;
}

unsigned short GridData::FindFlow(int x, int y, int z, int cellIdx, int maxDepth) {
    // kiloblocks FindFlow — BFS; fall test = floor of current cell (YN/YP on cur-sy)
    // maxDepth ≤ 7 → 15×15 = 225; stack buffers (no per-call heap).
    if (maxDepth <= 0 || y <= originY) return 0;
    if (maxDepth > 7) maxDepth = 7;
    const int base = 7 - maxDepth;
    const int w = maxDepth * 2 + 1;
    const int area = w * w; // ≤ 225
    int queue[225];
    uint8_t qx[225], qz[225];
    signed char dist[225];
    uint8_t dir[225];
    for (int i = 0; i < area; ++i) {
        dist[i] = -1;
        dir[i] = 0;
    }

    int index = cellIdx;
    if (index < 0) index = CoordToIndex(x, y, z);
    if (index < 0) return 0;

    int cx = maxDepth, cz = maxDepth;
    queue[0] = index;
    qx[0] = qz[0] = (uint8_t)maxDepth;
    dist[maxDepth * w + maxDepth] = 0;
    dir[maxDepth * w + maxDepth] = 0;
    int count = 1, head = 0, best = maxDepth;
    unsigned result = 0;
    int cur = index;

    auto atXP = [&](int wx, int wz) { return wx >= originX + sizeX - 1; };
    auto atXN = [&](int wx, int wz) { (void)wz; return wx <= originX; };
    auto atZP = [&](int wx, int wz) { (void)wx; return wz >= originZ + sizeZ - 1; };
    auto atZN = [&](int wx, int wz) { (void)wx; return wz <= originZ; };

    for (;;) {
        const int cell = cz * w + cx;
        const int d = dist[cell];
        int below = CoordToIndex(x + (cx - maxDepth), y - 1, z + (cz - maxDepth));
        bool canFall = false;
        if (below >= 0) {
            // kiloblocks: IsFlowAllowedYN(cur) & IsFlowAllowedYP(cur - sx_)
            canFall = (IsFlowAllowed(cur, FlowYN) & IsFlowAllowed(below, FlowYP)) != 0;
        } else if (y + (/*relative*/0) <= originY) {
            canFall = false;
        }
        if (d < best) {
            if (d > 0 && canFall) {
                result = (unsigned)dir[cell] << 6;
                best = d;
            } else if (!canFall) {
                int wx = x + (cx - maxDepth);
                int wz = z + (cz - maxDepth);
                auto tryVisit = [&](int ncell, int n, int nx, int nz, uint8_t bit) {
                    if (n < 0 || n >= (int)cellStates.size()) return;
                    if (dist[ncell] >= 0) return;
                    unsigned short s2 = cellStates[n];
                    if ((s2 & STATE_LIQUID_ANY) != 0 && (s2 & STATE_LEVEL_MASK) == 0) return;
                    FlowType outF = FlowXP, inF = FlowXN;
                    int ndx = nx - cx, ndz = nz - cz;
                    if (ndx > 0) { outF = FlowXP; inF = FlowXN; }
                    else if (ndx < 0) { outF = FlowXN; inF = FlowXP; }
                    else if (ndz > 0) { outF = FlowZP; inF = FlowZN; }
                    else { outF = FlowZN; inF = FlowZP; }
                    if ((IsFlowAllowed(cur, outF) & IsFlowAllowed(n, inF)) == 0) return;
                    if (!WaterThresholdTest(cur, n, d + base)) return;
                    // only enqueue if empty or non-source liquid (same gate as outer if)
                    if ((s2 & STATE_LIQUID_ANY) != 0 && (s2 & STATE_LEVEL_MASK) == 0) return;
                    dist[ncell] = (signed char)(d + 1);
                    dir[ncell] = (uint8_t)(bit | dir[cell]);
                    queue[count] = n;
                    qx[count] = (uint8_t)nx;
                    qz[count] = (uint8_t)nz;
                    ++count;
                };
                if (!atXP(wx, wz) && dist[cell + 1] < 0) {
                    int n = CoordToIndex(wx + 1, y, wz);
                    unsigned short s2 = n >= 0 ? cellStates[n] : 0xffff;
                    if (n >= 0 && ((s2 & STATE_LIQUID_ANY) == 0 || (s2 & STATE_LEVEL_MASK) != 0))
                        tryVisit(cell + 1, n, cx + 1, cz, (uint8_t)(maxDepth <= cx ? 1 : 0));
                }
                if (!atZP(wx, wz) && dist[cell + w] < 0) {
                    int n = CoordToIndex(wx, y, wz + 1);
                    unsigned short s2 = n >= 0 ? cellStates[n] : 0xffff;
                    if (n >= 0 && ((s2 & STATE_LIQUID_ANY) == 0 || (s2 & STATE_LEVEL_MASK) != 0))
                        tryVisit(cell + w, n, cx, cz + 1, (uint8_t)((maxDepth <= cz) ? 2 : 0));
                }
                if (!atXN(wx, wz) && cell >= 1 && dist[cell - 1] < 0) {
                    int n = CoordToIndex(wx - 1, y, wz);
                    unsigned short s2 = n >= 0 ? cellStates[n] : 0xffff;
                    if (n >= 0 && ((s2 & STATE_LIQUID_ANY) == 0 || (s2 & STATE_LEVEL_MASK) != 0))
                        tryVisit(cell - 1, n, cx - 1, cz, (uint8_t)((cx <= maxDepth) ? 4 : 0));
                }
                if (!atZN(wx, wz) && cell >= w && dist[cell - w] < 0) {
                    int n = CoordToIndex(wx, y, wz - 1);
                    unsigned short s2 = n >= 0 ? cellStates[n] : 0xffff;
                    if (n >= 0 && ((s2 & STATE_LIQUID_ANY) == 0 || (s2 & STATE_LEVEL_MASK) != 0))
                        tryVisit(cell - w, n, cx, cz - 1, (uint8_t)((cz <= maxDepth) ? 8 : 0));
                }
            }
            if (count <= head + 1) return (unsigned short)result;
        } else {
            if (d == best && canFall)
                result |= (unsigned)dir[cell] << 6;
            if (count <= head + 1) return (unsigned short)result;
        }
        ++head;
        if (head >= count) return (unsigned short)result;
        cx = qx[head];
        cur = queue[head];
        cz = qz[head];
    }
}

int GridData::GetWaterBlockHeight(int x, int y, int z, int dx, int dz) const {
    // kiloblocks GetWaterBlockHeight: center = (x,y,z); dx,dz select corner neighbours.
    // Return flag + h*8 in 0..0x80 (0x80 = full cell covered from above).
    const int index = CoordToIndex(x, y, z);
    if (index < 0 || index >= (int)cellStates.size()) return 0;
    const unsigned short st = cellStates[index];
    bool lava = false;
    if ((st & STATE_BIT_2000) == 0) {
        if ((st & STATE_BIT_3C0) == 0) return 0;
        lava = true;
    }

    // covered by same liquid above
    {
        int above = CoordToIndex(x, y + 1, z);
        if (above >= 0) {
            unsigned short ast = cellStates[above];
            bool same = lava
                ? ((ast & STATE_BIT_3C0) != 0 && (ast & STATE_BIT_2000) == 0)
                : ((ast & STATE_BIT_2000) != 0);
            if (same && (IsFlowAllowed(index, FlowYP) & IsFlowAllowed(above, FlowYN)) != 0)
                return 0x80;
        }
    }

    int sum = 14;
    unsigned floorH = 14;
    const int level = LiquidLevel(st);
    if (level != 0) {
        floorH = 0;
        sum = 15 - level * 2;
    }
    int flag = 0;
    unsigned own = 0;
    if (!materials.empty() && index < (int)cellTypes.size()) {
        unsigned char ty = cellTypes[index];
        if (ty < materials.size())
            own = (unsigned)MinWaterHeight(materials[ty].raw[1], materials[ty].raw[3], st);
    }
    if (floorH < own) {
        flag = 2;
        floorH = own;
    }

    auto isSameLiq = [&](unsigned short s) -> bool {
        if (lava) return (s & STATE_BIT_3C0) != 0 && (s & STATE_BIT_2000) == 0;
        return (s & STATE_BIT_2000) != 0;
    };
    auto minHAt = [&](int c, unsigned short s) -> unsigned {
        if (materials.empty() || c < 0 || c >= (int)cellTypes.size()) return 0;
        unsigned char ty = cellTypes[c];
        if (ty >= materials.size()) return 0;
        return (unsigned)MinWaterHeight(materials[ty].raw[1], materials[ty].raw[3], s);
    };
    auto visit = [&](int c) -> bool {
        if (c < 0 || c >= (int)cellStates.size()) return false;
        unsigned short s = cellStates[c];
        if (!isSameLiq(s)) return minHAt(c, s) == 0;
        int l = LiquidLevel(s);
        int h = (l == 0) ? 14 : (15 - l * 2);
        if (l == 0 && floorH < 14) floorH = 14;
        sum += h;
        unsigned mh = minHAt(c, s);
        if (floorH < mh) {
            flag = 2;
            floorH = mh;
        }
        return true;
    };
    auto flowX = [&](int a, int b, int dir) -> bool {
        if (a < 0 || b < 0) return false;
        return dir > 0
            ? (IsFlowAllowed(a, FlowXP) & IsFlowAllowed(b, FlowXN)) != 0
            : (IsFlowAllowed(a, FlowXN) & IsFlowAllowed(b, FlowXP)) != 0;
    };
    auto flowZ = [&](int a, int b, int dir) -> bool {
        if (a < 0 || b < 0) return false;
        return dir > 0
            ? (IsFlowAllowed(a, FlowZP) & IsFlowAllowed(b, FlowZN)) != 0
            : (IsFlowAllowed(a, FlowZN) & IsFlowAllowed(b, FlowZP)) != 0;
    };

    const bool atXP = (x >= originX + sizeX - 1);
    const bool atXN = (x <= originX);
    const bool atZP = (z >= originZ + sizeZ - 1);
    const bool atZN = (z <= originZ);
    const bool xStep = dx != 0 && !(dx > 0 ? atXP : atXN);
    const bool zStep = dz != 0 && !(dz > 0 ? atZP : atZN);
    const int x1 = dx > 0 ? x + 1 : x - 1;
    const int z1 = dz > 0 ? z + 1 : z - 1;
    const int i10 = xStep ? CoordToIndex(x1, y, z) : -1;
    const int i01 = zStep ? CoordToIndex(x, y, z1) : -1;
    const int i11 = (xStep && zStep) ? CoordToIndex(x1, y, z1) : -1;

    int count = 1;
    bool done = false;
    if (xStep && flowX(index, i10, dx) && visit(i10)) {
        count = 2;
        if (!zStep) {
            done = true;
        } else if (flowZ(i10, i11, dz) && visit(i11)) {
            if (flowX(i11, i01, -dx) && visit(i01)) {
                count = 4;
                done = true;
            } else {
                count = 3;
            }
        }
    }
    if (!done && zStep && flowZ(index, i01, dz) && visit(i01)) {
        const int base = count;
        count = base + 1;
        if (count != 4 && xStep && flowX(i01, i11, dx) && visit(i11)) {
            count = base + 2;
            if (count == 3) {
                if (flowZ(i11, i10, -dz) && visit(i10)) count = 4;
            }
        }
    }

    int h = sum / count;
    if (h < (int)floorH) h = (int)floorH;
    if (h < 14) {
        if (floorH == 0) flag = 2;
    } else {
        flag = 0;
    }
    return flag + h * 8;
}


static const int8_t kFlowDirection[25] = {
    10, 11, 12, 13, 14,
     9, 10, 12, 14, 15,
     8,  8, -1,  0,  0,
     7,  6,  4,  2,  1,
     6,  5,  4,  3,  2
};
static const float kFlowVector[16][2] = {
    { 1.0f, 0.0f }, { 0.92388f, 0.382683f }, { 0.707107f, 0.707107f },
    { 0.382683f, 0.92388f }, { 0.0f, 1.0f }, { -0.382684f, 0.92388f },
    { -0.707107f, 0.707107f }, { -0.92388f, 0.382683f }, { -1.0f, 0.0f },
    { -0.92388f, -0.382683f }, { -0.707107f, -0.707107f }, { -0.382683f, -0.92388f },
    { 0.0f, -1.0f }, { 0.382684f, -0.923879f }, { 0.707107f, -0.707107f },
    { 0.92388f, -0.382683f }
};

int GridData::GetWaterFlowDirection(int x, int y, int z) const {
    int index = CoordToIndex(x, y, z);
    if (index < 0) return -1;
    unsigned short st = cellStates[index];
    if ((st & STATE_LIQUID_ANY) == 0) return -1;
    unsigned level = (st & STATE_LEVEL_MASK) >> STATE_LEVEL_SHIFT;
    bool isWater = (st & STATE_BIT_2000) != 0;
    auto cmp = [&](int n) -> int {
        unsigned l = (cellStates[n] & STATE_LEVEL_MASK) >> STATE_LEVEL_SHIFT;
        return (int)(level < l) - (int)(l < level);
    };
    auto sameLiq = [&](unsigned short s) -> bool {
        if (isWater) return (s & STATE_BIT_2000) != 0;
        return (s & STATE_BIT_3C0) != 0 && (s & STATE_BIT_2000) == 0;
    };
    int fx = 2, fz = 2;
    auto tryDir = [&](int nx, int nz, FlowType outF, FlowType inF, int& axis) {
        int n = CoordToIndex(nx, y, nz);
        if (n < 0) return;
        if ((IsFlowAllowed(index, outF) & IsFlowAllowed(n, inF)) == 0) return;
        if (!sameLiq(cellStates[n])) return;
        axis = cmp(n) + 2; // for +dirs; for -dirs we subtract below
    };
    // +X
    {
        int n = CoordToIndex(x + 1, y, z);
        if (n >= 0 && (IsFlowAllowed(index, FlowXP) & IsFlowAllowed(n, FlowXN)) && sameLiq(cellStates[n]))
            fx = cmp(n) + 2;
    }
    // +Z
    {
        int n = CoordToIndex(x, y, z + 1);
        if (n >= 0 && (IsFlowAllowed(index, FlowZP) & IsFlowAllowed(n, FlowZN)) && sameLiq(cellStates[n]))
            fz = cmp(n) + 2;
    }
    // -X
    {
        int n = CoordToIndex(x - 1, y, z);
        if (n >= 0 && (IsFlowAllowed(index, FlowXN) & IsFlowAllowed(n, FlowXP)) && sameLiq(cellStates[n]))
            fx -= cmp(n);
    }
    // -Z
    {
        int n = CoordToIndex(x, y, z - 1);
        if (n >= 0 && (IsFlowAllowed(index, FlowZN) & IsFlowAllowed(n, FlowZP)) && sameLiq(cellStates[n]))
            fz -= cmp(n);
    }
    if (fx < 0) fx = 0; if (fx > 4) fx = 4;
    if (fz < 0) fz = 0; if (fz > 4) fz = 4;
    return kFlowDirection[fz * 5 + fx];
}

Vector GridData::GetWaterFlowDirectionVec(const Vector& p) const {
    int x = (int)std::floor(p.x);
    int y = (int)std::floor(p.y);
    int z = (int)std::floor(p.z);
    int d = GetWaterFlowDirection(x, y, z);
    if (d < 0) return Vector(0, 0, 0);
    return Vector(kFlowVector[d][0], 0.0f, kFlowVector[d][1]);
}

// ============================================================================
// Liquid simulation — ported from kiloblocks GridDataWater.cpp (clean-room of 1.x binary)
//
// Storage: type stays 0; liquid is STATE bits only.
//   0x2000 = water, 0x1C00 = level 0..7 (0 = source), 0x03C0 = lava presence / flow nibble
//   0x4000 = needs update
//
// SpreadWater/Lava: ONLY set 0x4000 on neighbours (kiloblocks wake()).
// UpdateOneWaterState: compute new level, SetCell, then queue Spread.
// ============================================================================

// ============================================================================
// Liquid simulation — kiloblocks GridDataWater.cpp behaviour
//   Spread* only marks 0x4000 (wake)
//   UpdateOneWaterState computes level + SetCell + queues Spread
//   CRITICAL: after Spread marks cells, same-tick materialization for EMPTY
//   receivers so flow is visible even if hierarchy scan order misses them.
// ============================================================================

// ============================================================================
// LIQUID ENGINE — port of kiloblocks GridDataWater.cpp + TrackedBits scan
//
// Why previous ports "never flowed":
//  hierarchy aux4000* desynced from cellStates 0x4000 -> UpdateWater visited
//  nothing. Queue flush dropped cmds. This version ALWAYS scans cellStates for
//  0x4000 (same as TrackedBits::FindNext walking data[i]&mask) and applies
//  SetCell/Spread synchronously like FlushStateBuffer in the same pass.
// ============================================================================

void GridData::SpreadWater(int x, int y, int z, int level) {
    // Wake-only (OR 0x4000). Rules:
    //   • always wake down (priority vertical fall)
    //   • if this cell canFall → NO new horizontal wakes (do not spread into air)
    //   • else if FindFlow finds a fall within radius → wake ONLY those dirs
    //     (cliff north → only +Z/-Z/… toward it; SW cliff → south+west)
    //   • else no fall in radius → wake all 4 (flat flood)
    // Existing horizontal arms are not cleared here; they age/maintain via
    // UpdateOneWaterState feed rules.
    static const int Hoff[4][2] = {{1,0},{-1,0},{0,1},{0,-1}};
    // FindFlow nibble: 0x40=+X 0x100=-X 0x80=+Z 0x200=-Z
    static const unsigned FlowMask[4] = {0x40u, 0x100u, 0x80u, 0x200u};
    int srcIdx = CoordToIndex(x, y, z);
    auto wake = [&](int ni, bool down) {
        if (ni < 0 || ni >= (int)cellTypes.size()) return;
        unsigned char t = cellTypes[ni];
        if (!materials.empty() && t < materials.size()) {
            if (materials[t].flowFlags() == 0)
                return;
        } else if (t != 0) {
            return;
        }
        unsigned short s = cellStates[ni];
        bool ok;
        if (down) {
            ok = (s & STATE_LIQUID_ANY) == 0
              || ((s & STATE_BIT_2000) != 0 && (s & STATE_LEVEL_MASK) > 0x400);
        } else {
            ok = ((s & STATE_LIQUID_ANY) == 0 && level < 7)
              || ((s & STATE_BIT_2000) != 0 && level < LiquidLevel(s));
            if (ok && srcIdx >= 0 && !WaterThresholdTest(srcIdx, ni, level))
                ok = false;
        }
        if (!ok) return;
        if ((s & STATE_BIT_4000) == 0)
            SetState(ni, (unsigned short)(s | STATE_BIT_4000));
    };

    int below = (y > originY) ? CoordToIndex(x, y - 1, z) : -1;
    int fY = (srcIdx >= 0) ? IsFlowAllowed(srcIdx, FlowYN) : 0;
    const bool canFall = (below >= 0 && fY != 0
                          && (IsFlowAllowed(below, FlowYP) & fY) != 0);

    if (below >= 0)
        wake(below, true);

    // canFall: vertical only — do not open NEW horizontal into air.
    if (canFall)
        return;

    unsigned flow = 0;
    if (srcIdx >= 0) {
        int depth = (level > 0 && level < 7) ? (7 - level) : 7;
        flow = FindFlow(x, y, z, srcIdx, depth) & 0x3c0u;
    }
    const bool prefer = flow != 0;
    for (int d = 0; d < 4; ++d) {
        if (prefer && (flow & FlowMask[d]) == 0)
            continue;
        wake(CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]), false);
    }
}

void GridData::SpreadLava(int x, int y, int z, int level) {
    // Same rules as SpreadWater. Lava radius uses depth 7-level but max horiz
    // level 6 (two-step effective reach vs water).
    static const int Hoff[4][2] = {{1,0},{-1,0},{0,1},{0,-1}};
    static const unsigned FlowMask[4] = {0x40u, 0x100u, 0x80u, 0x200u};
    int srcIdx = CoordToIndex(x, y, z);
    auto isLava = [](unsigned short s) {
        return (s & STATE_BIT_3C0) != 0 && (s & STATE_BIT_2000) == 0;
    };
    auto wake = [&](int ni, bool down) {
        if (ni < 0 || ni >= (int)cellTypes.size()) return;
        unsigned char t = cellTypes[ni];
        if (!materials.empty() && t < materials.size()) {
            if (materials[t].flowFlags() == 0)
                return;
        } else if (t != 0) {
            return;
        }
        unsigned short s = cellStates[ni];
        bool lava = isLava(s);
        bool ok;
        if (down) {
            ok = (s & STATE_LIQUID_ANY) == 0
              || (lava && (s & STATE_LEVEL_MASK) > 0x400);
        } else {
            ok = ((s & STATE_LIQUID_ANY) == 0 && level < 6)
              || (lava && level < LiquidLevel(s));
            if (ok && srcIdx >= 0 && !WaterThresholdTest(srcIdx, ni, level))
                ok = false;
        }
        if (!ok) return;
        if ((s & STATE_BIT_4000) == 0)
            SetState(ni, (unsigned short)(s | STATE_BIT_4000));
    };

    int below = (y > originY) ? CoordToIndex(x, y - 1, z) : -1;
    int fY = (srcIdx >= 0) ? IsFlowAllowed(srcIdx, FlowYN) : 0;
    const bool canFall = (below >= 0 && fY != 0
                          && (IsFlowAllowed(below, FlowYP) & fY) != 0);

    if (below >= 0)
        wake(below, true);
    if (canFall)
        return;

    unsigned flow = 0;
    if (srcIdx >= 0) {
        int depth = (level > 0 && level < 6) ? (7 - level) : 7;
        flow = FindFlow(x, y, z, srcIdx, depth) & 0x3c0u;
    }
    const bool prefer = flow != 0;
    for (int d = 0; d < 4; ++d) {
        if (prefer && (flow & FlowMask[d]) == 0)
            continue;
        wake(CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]), false);
    }
}


void GridData::UpdateOneWaterState(int x, int y, int z) {
    // kiloblocks UpdateOneWaterState — cells with flowFlags≠0 can hold liquid
    // (waterlog): type stays, state gets 0x3FC0 bits. flowFlags==0 → CLEAR only.
    int idx = CoordToIndex(x, y, z);
    if (idx < 0 || idx >= (int)cellStates.size()) return;
    unsigned short st = cellStates[idx];
    unsigned char type = cellTypes[idx];

    auto clearUpdate = [&]() {
        unsigned short s = cellStates[idx];
        if (s & STATE_BIT_4000)
            SetState(idx, (unsigned short)(s & ~STATE_BIT_4000));
    };

    // flowFlags==0 → cannot carry liquid (kiloblocks CLEAR)
    bool canHoldLiquid = true;
    if (!materials.empty() && type < materials.size()) {
        if (materials[type].flowFlags() == 0) {
            clearUpdate();
            return;
        }
        canHoldLiquid = true;
    } else if (type != 0) {
        clearUpdate();
        return;
    }
    (void)canHoldLiquid;

    const bool isWater = (st & STATE_BIT_2000) != 0;
    const bool isLava  = (st & STATE_BIT_3C0) != 0 && !isWater;
    // kiloblocks: lavaTick_ && LavaBurns(t) → newType = 0 (block gone, liquid remains)
    unsigned char writeType = type;
    if (isLava && lavaTick_ && LavaBurns(type))
        writeType = 0;
    // Waterlog host: non-air type that still has FTW — keep type on write
    // Burned hosts are not hosts: type becomes 0 with lava state only.
    const bool waterlogHost = (writeType != 0);

    // Write liquid result: pure air → type 0; waterlog host keeps block type
    auto writeLiquid = [&](unsigned short liquidNs, bool drying) {
        if (drying) {
            if (waterlogHost) {
                unsigned short keep = (unsigned short)(st & ~STATE_LIQUID_ANY & ~STATE_BIT_4000);
                SetCell(x, y, z, writeType, keep);
            } else {
                SetCell(x, y, z, 0, 0);
            }
            return;
        }
        if (waterlogHost) {
            unsigned short base = (unsigned short)(st & ~STATE_LIQUID_ANY & ~STATE_BIT_4000);
            unsigned short ns = (unsigned short)(base | (liquidNs & STATE_LIQUID_ANY)
                                                | (liquidNs & 0xC000));
            SetCell(x, y, z, writeType, ns);
        } else {
            SetCell(x, y, z, 0, liquidNs);
        }
    };

    static const int Hoff[4][2] = {{1,0},{-1,0},{0,1},{0,-1}};
    static const FlowType OutF[4] = {FlowXP, FlowXN, FlowZP, FlowZN};
    static const FlowType InF[4]  = {FlowXN, FlowXP, FlowZN, FlowZP};
    static const unsigned short DirBit[4] = {0x100, 0x40, 0x200, 0x80};

    auto mutual = [&](int a, int b, FlowType outF, FlowType inF) -> bool {
        if (a < 0 || b < 0) return false;
        return (IsFlowAllowed(a, outF) & IsFlowAllowed(b, inF)) != 0;
    };
    auto cannotFall = [&](int ni, int nx, int ny, int nz) -> bool {
        int f9 = IsFlowAllowed(ni, FlowYN);
        if (f9 == 0) return true;
        if (ny <= originY) return true;
        int bel = CoordToIndex(nx, ny - 1, nz);
        if (bel < 0) return true;
        return (IsFlowAllowed(bel, FlowYP) & f9) == 0;
    };
    auto isSolid = [&](int ni) -> bool {
        if (ni < 0 || ni >= (int)cellTypes.size()) return true;
        unsigned char t = cellTypes[ni];
        if (t == 0) {
            // type0 with liquid source counts as support
            unsigned short s = cellStates[ni];
            return (s & STATE_LIQUID_ANY) != 0 && LiquidLevel(s) == 0;
        }
        if (!materials.empty() && t < materials.size())
            return materials[t].col() != 0;
        return true;
    };

    auto makeWater = [](int level, unsigned flowNibble) -> unsigned short {
        if (level < 0) level = 0;
        if (level > 7) level = 7;
        return (unsigned short)(0xC000 | STATE_BIT_2000
            | ((level & 7) << STATE_LEVEL_SHIFT)
            | (flowNibble & STATE_BIT_3C0));
    };
    auto makeLava = [](int level, unsigned flowNibble) -> unsigned short {
        if (level < 0) level = 0;
        if (level > 7) level = 7;
        // lava: 0x3c0 present, 0x2000 clear; level in 0x1c00; flow nibble in low of 0x3c0
        return (unsigned short)(0xC000
            | ((level & 7) << STATE_LEVEL_SHIFT)
            | STATE_BIT_3C0
            | (flowNibble & 0x3C0));
    };

    int below = CoordToIndex(x, y - 1, z);
    int above = CoordToIndex(x, y + 1, z);

    // ---- Liquid interaction (kiloblocks UpdateOneWaterState) ----
    // 1.3.3 ids: cobble=23, obsidian=81 (2.0 used 0x5c / 0x51).
    //
    // Rules (any level, not only sources):
    //   • water + adjacent lava  → this water cell becomes cobble (23)
    //   • lava source + water    → obsidian (81)
    //   • flowing lava + water   → cobble (23)
    //   • water with lava above / lava with water above → same products
    auto hasAdjLava = [&]() -> bool {
        for (int d = 0; d < 4; ++d) {
            int ni = CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]);
            if (ni < 0) continue;
            unsigned short s = cellStates[ni];
            if ((s & STATE_BIT_3C0) == 0 || (s & STATE_BIT_2000) != 0) continue;
            if (!mutual(idx, ni, OutF[d], InF[d])) continue;
            return true;
        }
        if (above >= 0) {
            unsigned short as = cellStates[above];
            if ((as & STATE_BIT_3C0) != 0 && (as & STATE_BIT_2000) == 0
                && mutual(idx, above, FlowYP, FlowYN))
                return true;
        }
        if (below >= 0) {
            unsigned short bs = cellStates[below];
            if ((bs & STATE_BIT_3C0) != 0 && (bs & STATE_BIT_2000) == 0
                && mutual(idx, below, FlowYN, FlowYP))
                return true;
        }
        return false;
    };
    auto hasAdjWater = [&]() -> bool {
        for (int d = 0; d < 4; ++d) {
            int ni = CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]);
            if (ni < 0) continue;
            if ((cellStates[ni] & STATE_BIT_2000) == 0) continue;
            if (!mutual(idx, ni, OutF[d], InF[d])) continue;
            return true;
        }
        if (above >= 0 && (cellStates[above] & STATE_BIT_2000)
            && mutual(idx, above, FlowYP, FlowYN))
            return true;
        if (below >= 0 && (cellStates[below] & STATE_BIT_2000)
            && mutual(idx, below, FlowYN, FlowYP))
            return true;
        return false;
    };
    auto wakeLavaNeigh = [&]() {
        for (int d = 0; d < 4; ++d) {
            int ni = CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]);
            if (ni >= 0 && (cellStates[ni] & STATE_BIT_3C0) && !(cellStates[ni] & STATE_BIT_2000))
                SetState(ni, (unsigned short)(cellStates[ni] | STATE_BIT_4000));
        }
        if (above >= 0 && (cellStates[above] & STATE_BIT_3C0) && !(cellStates[above] & STATE_BIT_2000))
            SetState(above, (unsigned short)(cellStates[above] | STATE_BIT_4000));
        if (below >= 0 && (cellStates[below] & STATE_BIT_3C0) && !(cellStates[below] & STATE_BIT_2000))
            SetState(below, (unsigned short)(cellStates[below] | STATE_BIT_4000));
    };
    auto wakeWaterNeigh = [&]() {
        for (int d = 0; d < 4; ++d) {
            int ni = CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]);
            if (ni >= 0 && (cellStates[ni] & STATE_BIT_2000))
                SetState(ni, (unsigned short)(cellStates[ni] | STATE_BIT_4000));
        }
        if (above >= 0 && (cellStates[above] & STATE_BIT_2000))
            SetState(above, (unsigned short)(cellStates[above] | STATE_BIT_4000));
        if (below >= 0 && (cellStates[below] & STATE_BIT_2000))
            SetState(below, (unsigned short)(cellStates[below] | STATE_BIT_4000));
    };

    if (isWater && hasAdjLava()) {
        // Any water (source or flowing) contacting lava → cobble
        SetCell(x, y, z, 23, (unsigned short)(st & 0xC03F));
        wakeLavaNeigh();
        return;
    }
    if (isLava && hasAdjWater()) {
        // Lava source → obsidian; flowing lava → cobble
        unsigned char solid = (LiquidLevel(st) == 0) ? (unsigned char)81 : (unsigned char)23;
        SetCell(x, y, z, solid, (unsigned short)(st & 0xC03F));
        wakeWaterNeigh();
        return;
    }

    //
    // Feed scan
    // kind: 0 empty air, 1 water, 2 lava
    // ========================================================================
    int kind = 0;
    int level = 8;
    int sourceNeigh = 0;
    int minLevel = 8;

    if (isWater) {
        kind = 1;
        level = LiquidLevel(st);
    } else if (isLava) {
        kind = 2;
        level = LiquidLevel(st);
    }

    // kiloblocks minH = current MinWaterHeight — gates feed onto partial BH
    int minH = 0;
    int selfWaterLevel = 0;
    if (!materials.empty() && type < materials.size()) {
        const Material& selfM = materials[type];
        minH = MinWaterHeight(selfM.raw[0x01], selfM.raw[0x03], st);
        selfWaterLevel = (int)selfM.raw[0x04];
    }

    // DirBit[d] = flow-nibble bit on the NEIGHBOUR that points toward this cell.
    // Hoff: +X,-X,+Z,-Z → neighbour must carry 0x100,0x40,0x200,0x80 respectively
    // (kiloblocks UpdateOneWaterState feed gates).
    static const unsigned short TowardUs[4] = {0x100, 0x40, 0x200, 0x80};

    for (int d = 0; d < 4; ++d) {
        int nx = x + Hoff[d][0], nz = z + Hoff[d][1];
        int ni = CoordToIndex(nx, y, nz);
        if (ni < 0) continue;
        if (!mutual(idx, ni, OutF[d], InF[d])) continue;
        unsigned short s = cellStates[ni];
        if ((s & STATE_LIQUID_ANY) == 0) continue;

        bool neighWater = (s & STATE_BIT_2000) != 0;
        bool neighLava  = (s & STATE_BIT_3C0) != 0 && !neighWater;
        int nl = LiquidLevel(s);

        // kiloblocks feed height gate (UpdateOneWaterState):
        //   accept if nl <= self.waterLevel OR minH <= neigh.MinWaterHeight
        int neighMinH = 0;
        if (!materials.empty() && cellTypes[ni] < materials.size()) {
            const Material& nm = materials[cellTypes[ni]];
            neighMinH = MinWaterHeight(nm.raw[0x01], nm.raw[0x03], s);
        }
        bool heightOk = (nl <= selfWaterLevel) || (minH <= neighMinH);

        // Flow-nibble direction (kiloblocks): source (nl==0) always ok; flowing
        // feeds this side only if nibble is empty (flat flood) OR points at us.
        auto nibbleOk = [&]() -> bool {
            if (nl == 0) return true;
            unsigned short nib = (unsigned short)(s & STATE_BIT_3C0);
            return nib == 0 || (nib & TowardUs[d]) != 0;
        };

        // canFall on neighbour: blocks NEW horizontal into empty cells, but must
        // NOT destroy an arm that already exists (self already same liquid).
        const bool selfHasWater = isWater;
        const bool selfHasLava  = isLava;
        auto fallGate = [&](bool selfHas) -> bool {
            if (cannotFall(ni, nx, y, nz)) return true;
            return selfHas; // maintain existing horizontal arm
        };

        if (kind == 0 || kind == 1) {
            if (neighWater) {
                bool ok = (nl == 0);
                if (!ok && nl != 7 && nibbleOk() && fallGate(selfHasWater)) ok = true;
                if (ok && !heightOk) ok = false;
                if (ok) {
                    if (nl == 0) ++sourceNeigh;
                    if (nl < minLevel) minLevel = nl;
                    if (kind == 0) { kind = 1; level = nl; }
                    else if (nl < level) level = nl;
                }
            }
        }
        if (kind == 0 || kind == 2) {
            if (neighLava) {
                if (!lavaTick_) continue;
                if (nl >= 6) continue;
                bool ok = (nl == 0);
                if (!ok && nibbleOk() && fallGate(selfHasLava)) ok = true;
                if (ok && !heightOk) ok = false;
                if (ok) {
                    if (nl == 0) ++sourceNeigh;
                    if (nl < minLevel) minLevel = nl;
                    if (kind == 0) { kind = 2; level = nl; }
                    else if (kind == 2 && nl < level) level = nl;
                }
            }
        }
    }

    bool waterAbove = above >= 0 && (cellStates[above] & STATE_BIT_2000)
                      && mutual(idx, above, FlowYP, FlowYN);
    bool lavaAbove  = above >= 0
                      && (cellStates[above] & STATE_BIT_3C0)
                      && !(cellStates[above] & STATE_BIT_2000)
                      && mutual(idx, above, FlowYP, FlowYN);

    if (waterAbove && (kind == 0 || kind == 1)) {
        kind = 1;
        level = 1;
        minLevel = 0; // falling column
    }
    if (lavaAbove && (kind == 0 || kind == 2)) {
        // only absorb lava-above on lavaTick; else keep dirty
        if (!lavaTick_ && kind != 2) {
            // empty under lava: wait for lavaTick (kiloblocks keep=false)
            return; // keep 0x4000
        }
        if (lavaTick_) {
            kind = 2;
            level = 1;
            minLevel = 0;
        }
    }

    // kiloblocks: empty/non-lava cell adjacent to lava while !lavaTick_ → keep=false
    // (do NOT clear 0x4000). Horizontal SpreadLava wakes these; without this they
    // were clearUpdate()'d on the next water deadline and never filled on lavaTick.
    if (kind == 0 && !lavaTick_) {
        bool waitLava = false;
        for (int d = 0; d < 4; ++d) {
            int ni = CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]);
            if (ni < 0) continue;
            unsigned short s = cellStates[ni];
            if ((s & STATE_BIT_3C0) == 0 || (s & STATE_BIT_2000) != 0) continue;
            if (!mutual(idx, ni, OutF[d], InF[d])) continue;
            waitLava = true;
            break;
        }
        if (waitLava)
            return; // keep 0x4000
    }

    // Support under cell: solid or same-liquid source
    bool supported = false;
    if (below < 0 || y <= originY) {
        supported = true;
    } else {
        unsigned char bt = cellTypes[below];
        unsigned short bs = cellStates[below];
        if (bt != 0) {
            if (!materials.empty() && bt < materials.size())
                supported = materials[bt].col() != 0;
            else
                supported = true;
        } else if ((bs & STATE_LIQUID_ANY) != 0 && LiquidLevel(bs) == 0) {
            // source liquid below supports
            supported = true;
        } else {
            // cannot fall through floor → treated as supported for source rule
            int f8 = IsFlowAllowed(idx, FlowYN);
            if (f8 == 0 || (IsFlowAllowed(below, FlowYP) & f8) == 0)
                supported = true;
        }
    }

    // Horiz feed present if any accepted neighbour contributed (minLevel starts at 8).
    const bool hasHorizFeed = (minLevel < 8);

    // ---- WATER ----
    // binary/kiloblocks L30c8 / L3114 / L3180 + 1.3.3 source stability:
    //   • sourceNeigh>=2 + supported → promote to source
    //   • source (level 0) stays source when processed; 0x4000 cleared after so
    //     it is not re-ticked until woken (placed/hanging sources persist in 1.3.3)
    //   • no horiz feed + no water above + canFall → dry immediately (L3180)
    //   • no feed + !canFall → level+1 age (L37d0 shelf)
    //   • one logical step per cell per deadline (UpdateWater single pass)
    if (kind == 1) {
        const int curLevel = isWater ? LiquidLevel(st) : -1;
        int fY = IsFlowAllowed(idx, FlowYN);
        const bool canFall = (below >= 0 && y > originY
            && fY != 0 && (IsFlowAllowed(below, FlowYP) & fY) != 0);

        int newLevel;
        if (waterAbove) {
            newLevel = 1;
        } else if (!isWater) {
            newLevel = (minLevel < 7) ? (minLevel + 1) : 8;
        } else if (curLevel == 0) {
            // Existing source: keep (1.3.3 hanging/placed source). Promote below
            // may still force source on non-source cells.
            newLevel = 0;
        } else if (minLevel < 7) {
            newLevel = minLevel + 1;
            if (newLevel > 7) newLevel = 8;
        } else {
            // No accepted horiz feed, no water above.
            // Binary L3180 dries immediately when canFall — that snaps off the
            // whole horizontal arm the moment support under a parent is removed.
            // Instead age level+1 every deadline (shelf and unsupported alike).
            // SpreadWater still wakes down so residual liquid falls while the
            // cell ages; children age on their own ticks instead of vanishing.
            newLevel = (curLevel < 0 ? 1 : curLevel + 1);
            if (newLevel > 7) newLevel = 8;
        }

        if (newLevel < 8 && sourceNeigh >= 2 && supported)
            newLevel = 0;

        if (newLevel >= 8) {
            writeLiquid(0, true);
            for (int d = 0; d < 4; ++d) {
                int ni = CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]);
                if (ni >= 0 && (cellStates[ni] & STATE_BIT_2000))
                    SetState(ni, (unsigned short)(cellStates[ni] | STATE_BIT_4000));
            }
            if (below >= 0) {
                unsigned char bt = cellTypes[below];
                bool can = (bt == 0);
                if (!can && !materials.empty() && bt < materials.size())
                    can = materials[bt].flowFlags() != 0;
                if (can)
                    SetState(below, (unsigned short)(cellStates[below] | STATE_BIT_4000));
            }
            return;
        }

        unsigned flowN = 0;
        if (newLevel > 0) {
            if (!canFall) {
                flowN = FindFlow(x, y, z, idx, 7 - newLevel);
            } else {
                // Keep prior horizontal nibble so already-built arms still see a
                // direction toward them for feed maintenance; Spread will not
                // open NEW horizontal while canFall.
                flowN = (unsigned)(st & STATE_BIT_3C0);
            }
        }
        writeLiquid(makeWater(newLevel, flowN), false);
        if (newLevel < 7)
            SpreadWater(x, y, z, newLevel);
        // Stable source: clear 0x4000 (only re-run when a neighbour wakes us).
        // Aging shelf with no feed: re-arm so we keep stepping.
        clearUpdate();
        if (newLevel > 0 && !waterAbove && !hasHorizFeed) {
            unsigned short s = cellStates[idx];
            SetState(idx, (unsigned short)(s | STATE_BIT_4000));
        }
        return;
    }

    // ---- LAVA ----
    // kiloblocks: only mutate on lavaTick_; !lavaTick_ → keep 0x4000 (return).
    // L3114/L3180-style: unfed + canFall → dry; unfed + !canFall → age.
    // level-0 source persists (clear 0x4000 after write; re-run only when woken).
    if (kind == 2) {
        if (!lavaTick_) {
            return; // keep=false
        }
        const int curLevel = isLava ? LiquidLevel(st) : -1;
        int fY = IsFlowAllowed(idx, FlowYN);
        const bool canFall = (below >= 0 && y > originY
            && fY != 0 && (IsFlowAllowed(below, FlowYP) & fY) != 0);

        int newLevel;
        if (lavaAbove) {
            newLevel = 1;
        } else if (!isLava) {
            if (minLevel < 6)
                newLevel = minLevel + 1 + (minLevel != 1 ? 1 : 0);
            else
                newLevel = 8;
        } else if (curLevel == 0) {
            newLevel = 0;
        } else if (minLevel < 6) {
            newLevel = minLevel + 1 + (minLevel != 1 ? 1 : 0);
            if (newLevel > 6) newLevel = 8;
        } else {
            // Same as water: no feed → age (do not instant-dry on canFall).
            int step = (curLevel < 0 ? 1 : curLevel + 1 + (curLevel != 1 ? 1 : 0));
            newLevel = step;
            if (newLevel > 6) newLevel = 8;
        }

        if (newLevel < 8 && sourceNeigh >= 2 && supported)
            newLevel = 0;

        if (newLevel >= 8) {
            writeLiquid(0, true);
            for (int d = 0; d < 4; ++d) {
                int ni = CoordToIndex(x + Hoff[d][0], y, z + Hoff[d][1]);
                if (ni >= 0 && (cellStates[ni] & STATE_BIT_3C0) && !(cellStates[ni] & STATE_BIT_2000))
                    SetState(ni, (unsigned short)(cellStates[ni] | STATE_BIT_4000));
            }
            if (below >= 0) {
                unsigned char bt = cellTypes[below];
                bool can = (bt == 0);
                if (!can && !materials.empty() && bt < materials.size())
                    can = materials[bt].flowFlags() != 0;
                if (can)
                    SetState(below, (unsigned short)(cellStates[below] | STATE_BIT_4000));
            }
            return;
        }

        unsigned flowN = 0;
        if (newLevel > 0 && newLevel < 6) {
            if (!canFall) {
                unsigned short fl = FindFlow(x, y, z, idx, 7 - newLevel);
                if (fl) flowN = fl;
            } else {
                flowN = (unsigned)(st & STATE_BIT_3C0);
            }
        }
        writeLiquid(makeLava(newLevel, flowN), false);
        if (newLevel < 6)
            SpreadLava(x, y, z, newLevel);
        clearUpdate();
        if (newLevel > 0 && !lavaAbove && !hasHorizFeed) {
            unsigned short s = cellStates[idx];
            SetState(idx, (unsigned short)(s | STATE_BIT_4000));
        }
        return;
    }

    // kind == 0 air, no feed
    clearUpdate();
}

void GridData::TickWater(int deltaMs, int maxSteps) {
    if (deltaMs < 0) deltaMs = 0;
    if (deltaMs > 200) deltaMs = 200;
    waterClockMs_ += deltaMs;
    const int now = waterClockMs_;
    waterWasDue_ = (now >= waterDeadline_) ? 1 : 0;
    if (!waterWasDue_)
        return;
    waterDeadline_ = now + waterPeriod_;
    lavaTick_ = false;
    if (now >= waterLongDeadline_) {
        waterLongDeadline_ = now + waterPeriod_ * 8;
        lavaTick_ = true;
    }
    UpdateWater(maxSteps);
}

void GridData::UpdateWater(int maxSteps) {
    // Default (release / binary+kiloblocks cadence):
    //   waterPeriod_ = 200 ms; each deadline processes every cell that was
    //   already 0x4000 at scan start. Spread* only marks neighbours for the
    //   *next* deadline → one hop per period (visible classic flow speed).
    //
    // Debug instant (debugInstantLiquid_): same-tick wake-queue cascade so a
    // whole flood can resolve in one deadline. Not for release; toggle via
    // SetDebugInstantLiquid / future debug menu (docs/DEBUG.md).
    //
    // Hierarchy scan + high maxSteps: process the full active set (no old
    // maxSteps=200 starvation). Soft cap only for pathological oceans.
    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0) return;
    if (cellStates.empty()) return;
    if (maxSteps <= 0) maxSteps = 8192;

    const int total = (int)cellStates.size();
    if (waterScanCursor_ < 0 || waterScanCursor_ >= total)
        waterScanCursor_ = 0;

    waterWakeQueue_.clear();
    // Only enqueue same-tick wakes when instant debug is on.
    waterUpdateActive_ = debugInstantLiquid_;

    auto processOne = [&](int idx) {
        if (idx < 0 || idx >= total) return;
        if ((cellStates[idx] & STATE_BIT_4000) == 0) return;
        int wx = 0, wy = 0, wz = 0;
        IndexToWorldImpl(*this, idx, wx, wy, wz);
        UpdateOneWaterState(wx, wy, wz);
    };

    int processed = 0;

    // Hierarchical scan of cells dirty at deadline start.
    // aux4000L0_[b] != 0 ⇒ at least one dirty in [b<<4, (b<<4)+16).
    const int n0 = (int)aux4000L0_.size();
    if (n0 > 0) {
        int startBlock = waterScanCursor_ >> 4;
        if (startBlock >= n0) startBlock = 0;
        int blocksVisited = 0;
        int b = startBlock;
        while (blocksVisited < n0 && processed < maxSteps) {
            if (aux4000L0_[(size_t)b]) {
                const int base = b << 4;
                const int end = base + 16 < total ? base + 16 : total;
                for (int idx = base; idx < end && processed < maxSteps; ++idx) {
                    if (cellStates[idx] & STATE_BIT_4000) {
                        processOne(idx);
                        ++processed;
                    }
                }
            }
            ++blocksVisited;
            ++b;
            if (b >= n0) b = 0;
        }
        waterScanCursor_ = (b << 4) % (total > 0 ? total : 1);
    } else {
        int visited = 0;
        int idx = waterScanCursor_;
        while (visited < total && processed < maxSteps) {
            if (cellStates[idx] & STATE_BIT_4000) {
                processOne(idx);
                ++processed;
            }
            ++visited;
            ++idx;
            if (idx >= total) idx = 0;
        }
        waterScanCursor_ = idx;
    }

    // Debug only: drain wakes raised during this deadline (multi-hop flood).
    if (debugInstantLiquid_) {
        size_t qh = 0;
        while (qh < waterWakeQueue_.size() && processed < maxSteps) {
            int idx = waterWakeQueue_[qh++];
            if (idx < 0 || idx >= total) continue;
            if ((cellStates[idx] & STATE_BIT_4000) == 0) continue;
            processOne(idx);
            ++processed;
        }
    }

    waterUpdateActive_ = false;
    waterWakeQueue_.clear();
}

int GridData::ChunkDataSize() const {
    // Ghidra @ 0xb2360: return *(this+0x5c) * 0x3000 + 0x210
    // +0x5c = ry_ = sizeY / 16
    int ry = sizeY > 0 ? (sizeY + 15) / 16 : 0;
    return ry * 0x3000 + 0x210;
}

void GridData::EnsureChunkBuffers() {
    const int raw = ChunkDataSize();
    if ((int)chunk_.size() < raw) chunk_.assign((size_t)raw, 0);
    const int bound = LZ4CompressBound(raw) + 0x10;
    if ((int)compressed_.size() < bound) compressed_.assign((size_t)bound, 0);
}

void GridData::CopyRegionsToChunk(int rx, int rz) {
    // Binary / kiloblocks column layout (GridDataChunk.cpp):
    //   types:  sizeY*16 rows × 16 x  (row r = lz*sizeY + ly)
    //   states: same order, uint16 each
    //   sun @ ry*0x3000, size 0x210:
    //     +0x000 sunTop [16 z][16 x]  — first open sky height (uint8 y+1 after stop)
    //     +0x100 sunUsed[16 z][16 x]  — highest solid/liquid + 1
    //     +0x200 maxHeight4 [4 z][4 x] — max sunUsed in each 4×4 XZ tile
    // Original Region::Update skips tiles with maxHeight4==0 → empty mesh until
    // a local edit rebuilds height. We must write real sun tables for reverse
    // compatibility. Load still tolerates all-zero sun (our engine ignores it).
    EnsureChunkBuffers();
    const int ry = sizeY > 0 ? (sizeY + 15) / 16 : 0;
    uint8_t* types = chunk_.data();
    uint8_t* states = chunk_.data() + ry * 0x1000;
    uint8_t* sun = chunk_.data() + ry * 0x3000;
    std::memset(chunk_.data(), 0, (size_t)ChunkDataSize());

    // World key from column meta (not origin+rx*16) — ring-safe identity.
    const int wx0 = ColumnWorldX(rx, rz);
    const int wz0 = ColumnWorldZ(rx, rz);
    bool tracked = false;

    for (int lz = 0; lz < 16; ++lz) {
        for (int ly = 0; ly < sizeY; ++ly) {
            const int row = lz * sizeY + ly;
            for (int lx = 0; lx < 16; ++lx) {
                const int idx = CoordToIndex(wx0 + lx, originY + ly, wz0 + lz);
                if (idx < 0 || idx >= (int)cellTypes.size()) continue;
                const int tOff = row * 16 + lx;
                types[tOff] = cellTypes[(size_t)idx];
                uint16_t st = (idx < (int)cellStates.size()) ? cellStates[(size_t)idx] : 0;
                std::memcpy(states + tOff * 2, &st, 2);
                if (st & 0xC000) tracked = true;
            }
        }
    }

    // --- sunTop / sunUsed / maxHeight4 (kiloblocks UpdateSunRays column scan) ---
    uint8_t sunTop[16][16];
    uint8_t sunUsed[16][16];
    std::memset(sunTop, 0, sizeof(sunTop));
    std::memset(sunUsed, 0, sizeof(sunUsed));

    const int sy = sizeY > 0 ? sizeY : 0;
    for (int lz = 0; lz < 16; ++lz) {
        for (int lx = 0; lx < 16; ++lx) {
            int y = sy - 1;
            int highest = -1;
            bool seenLiquid = false;
            bool stopped = false;
            while (y >= 0) {
                const int idx = CoordToIndex(wx0 + lx, originY + y, wz0 + lz);
                unsigned char t = 0;
                unsigned short st = 0;
                if (idx >= 0 && idx < (int)cellTypes.size()) {
                    t = cellTypes[(size_t)idx];
                    if (idx < (int)cellStates.size())
                        st = cellStates[(size_t)idx];
                }
                if (highest < y) {
                    if (t != 0 || HasLiquidState(st))
                        highest = y;
                }
                // simpleLighting path: second liquid cell stops the sun column
                if (HasLiquidState(st)) {
                    if (seenLiquid) {
                        stopped = true;
                        break;
                    }
                    seenLiquid = true;
                }
                // Sun height for EXP1: stop on non-air non-liquid (opaque enough for
                // maxHeight4). Avoid IsLightFlowAllowed per cell — that dominated
                // SaveColumn cost and tanked SetView / menu FPS.
                if (t != 0 && !HasLiquidState(st)) {
                    stopped = true;
                    break;
                }
                --y;
            }
            (void)stopped;
            int top = y + 1;
            int used = highest + 1;
            if (top < 0) top = 0;
            if (top > 255) top = 255;
            if (used < 0) used = 0;
            if (used > 255) used = 255;
            sunTop[lz][lx] = (uint8_t)top;
            sunUsed[lz][lx] = (uint8_t)used;
        }
    }

    for (int r = 0; r < 16; ++r) {
        std::memcpy(sun + r * 16, sunTop[r], 16);
        std::memcpy(sun + 0x100 + r * 16, sunUsed[r], 16);
    }
    for (int z4 = 0; z4 < 4; ++z4) {
        for (int x4 = 0; x4 < 4; ++x4) {
            int maxUsed = 0;
            for (int lz = z4 * 4; lz < z4 * 4 + 4; ++lz)
                for (int lx = x4 * 4; lx < x4 * 4 + 4; ++lx) {
                    int u = sunUsed[lz][lx];
                    if (u > maxUsed) maxUsed = u;
                }
            sun[0x200 + z4 * 4 + x4] = (uint8_t)maxUsed;
        }
    }

    chunkFlags_ = tracked ? 1 : 0;
}

void GridData::CopyChunkToRegions(int rx, int rz) {
    if (chunk_.empty()) return;
    const int ry = sizeY > 0 ? (sizeY + 15) / 16 : 0;
    const uint8_t* types = chunk_.data();
    const uint8_t* states = chunk_.data() + ry * 0x1000;
    // Prefer meta; LoadColumn stamps world before calling us.
    const int wx0 = ColumnWorldX(rx, rz);
    const int wz0 = ColumnWorldZ(rx, rz);
    for (int lz = 0; lz < 16; ++lz) {
        for (int ly = 0; ly < sizeY; ++ly) {
            const int row = lz * sizeY + ly;
            for (int lx = 0; lx < 16; ++lx) {
                const int idx = CoordToIndex(wx0 + lx, originY + ly, wz0 + lz);
                if (idx < 0 || idx >= (int)cellTypes.size()) continue;
                const int tOff = row * 16 + lx;
                cellTypes[(size_t)idx] = types[tOff];
                uint16_t st = 0;
                std::memcpy(&st, states + tOff * 2, 2);
                cellStates[(size_t)idx] = st;
            }
        }
    }
}

void GridData::SaveChunk() {
    if (!storage_) return;
    EnsureChunkBuffers();
    const int raw = ChunkDataSize();
    const int n = LZ4Compress((const char*)chunk_.data(), (char*)compressed_.data() + 0x10, raw);
    uint8_t* h = compressed_.data();
    int32_t wx = chunkWorldX_, wz = chunkWorldZ_, fl = chunkFlags_, cn = n;
    std::memcpy(h + 0, &wx, 4);
    std::memcpy(h + 4, &wz, 4);
    std::memcpy(h + 8, &fl, 4);
    std::memcpy(h + 12, &cn, 4);
    storage_->WriteObject(EncodeWorldPos(chunkWorldX_, chunkWorldZ_), compressed_.data(), n + 0x10);
}

bool GridData::LoadChunk(int worldX, int worldZ, bool& loaded) {
    loaded = false;
    if (!storage_) return false;
    EnsureChunkBuffers();
    int size = LZ4CompressBound(ChunkDataSize()) + 0x10;
    if ((int)compressed_.size() < size) compressed_.assign((size_t)size, 0);
    if (!storage_->ReadObject(EncodeWorldPos(worldX, worldZ), compressed_.data(), size))
        return false;
    if (size == 0) return true;  // missing object
    int32_t hx = 0, hz = 0;
    std::memcpy(&hx, compressed_.data(), 4);
    std::memcpy(&hz, compressed_.data() + 4, 4);
    if (hx != worldX || hz != worldZ) return false;
    loaded = true;
    LZ4Uncompress((const char*)compressed_.data() + 0x10, (char*)chunk_.data(), ChunkDataSize());
    chunkWorldX_ = hx;
    chunkWorldZ_ = hz;
    std::memcpy(&chunkFlags_, compressed_.data() + 8, 4);
    return true;
}

bool GridData::SaveColumn(int rx, int rz, bool useTransaction) {
    if (!storage_ || sizeX <= 0 || sizeZ <= 0) return false;
    // Prefer column meta world (stable across future ring remaps)
    chunkWorldX_ = ColumnWorldX(rx, rz);
    chunkWorldZ_ = ColumnWorldZ(rx, rz);
    CopyRegionsToChunk(rx, rz);
    // SetView leaving-strip used to Begin/Commit per column → multi-ms hitch
    // every chunk boundary (rxCount or rzCount disk txns). Batch under one txn.
    if (useTransaction) {
        const bool txn = storage_->BeginTransaction();
        SaveChunk();
        if (txn && !storage_->CommitTransaction()) {
            storage_->CancelTransaction();
            return false;
        }
    } else {
        SaveChunk();
    }
    ClearColumnModified(rx, rz);
    return true;
}

bool GridData::LoadColumn(int rx, int rz, int worldX, int worldZ) {
    if (!storage_) return false;
    bool loaded = false;
    if (!LoadChunk(worldX, worldZ, loaded) || !loaded) return false;
    // Stamp world key BEFORE CopyChunkToRegions (reads ColumnWorldX/Z).
    EnsureColumnsSize();
    {
        ChunkColumn& c = ColumnAt(rx, rz);
        c.worldX = worldX;
        c.worldZ = worldZ;
        c.modified = false;
        c.pending = false;
    }
    CopyChunkToRegions(rx, rz);
    // Saved liquid often has no 0x4000; wake flow without SetState side-effects
    // (SetState was MarkColumnModified + mesh dirty → boundary hitch cascade).
    const int x0 = worldX;
    const int z0 = worldZ;
    for (int lz = 0; lz < 16; ++lz) {
        for (int lx = 0; lx < 16; ++lx) {
            for (int ly = 0; ly < sizeY; ++ly) {
                int idx = CoordToIndex(x0 + lx, originY + ly, z0 + lz);
                if (idx < 0 || idx >= (int)cellStates.size()) continue;
                unsigned short s = cellStates[(size_t)idx];
                if ((s & STATE_LIQUID_ANY) == 0) continue;
                if (s & STATE_BIT_4000) continue;
                cellStates[(size_t)idx] = (unsigned short)(s | STATE_BIT_4000);
                UpdateHierarchy4000(idx, true);
            }
        }
    }
    return true;
}

bool GridData::OpenStorage(const char* path, bool createIfMissing) {
    CloseStorage();
    ownedStorage_.reset(new StorageFile());
    if (ownedStorage_->Open(path, StorageFile::kDefaultPageSize)) {
        storage_ = ownedStorage_.get();
        return true;
    }
    if (!createIfMissing) {
        ownedStorage_.reset();
        return false;
    }
    if (!ownedStorage_->Create(path, StorageFile::kDefaultPageSize, StorageFile::kHeaderSize)) {
        ownedStorage_.reset();
        return false;
    }
    storage_ = ownedStorage_.get();
    return true;
}

void GridData::CloseStorage() {
    // Flush deferred leave blobs before dropping the file handle.
    if (storage_ && !pendingBlobSaves_.empty()) {
        while (!pendingBlobSaves_.empty()) {
            PendingBlobSave blob = std::move(pendingBlobSaves_.back());
            pendingBlobSaves_.pop_back();
            if (blob.bytes.empty()) continue;
            EnsureChunkBuffers();
            const int raw = ChunkDataSize();
            if ((int)blob.bytes.size() < raw) continue;
            const int bound = LZ4CompressBound(raw) + 0x10;
            if ((int)compressed_.size() < bound) compressed_.assign((size_t)bound, 0);
            const int n = LZ4Compress((const char*)blob.bytes.data(),
                                     (char*)compressed_.data() + 0x10, raw);
            uint8_t* h = compressed_.data();
            int32_t wxi = blob.worldX, wzi = blob.worldZ, fl = 0, cn = n;
            std::memcpy(h + 0, &wxi, 4);
            std::memcpy(h + 4, &wzi, 4);
            std::memcpy(h + 8, &fl, 4);
            std::memcpy(h + 12, &cn, 4);
            storage_->WriteObject(EncodeWorldPos(blob.worldX, blob.worldZ),
                                  compressed_.data(), n + 0x10);
        }
    }
    pendingBlobSaves_.clear();
    storage_ = nullptr;
    ownedStorage_.reset();
}

bool GridData::SaveWorld(const char* path) {
    // Flush *modified* resident columns only (kiloblocks ChunkColumn.modified).
    // Full-window SaveColumn was O(cols × sizeY × material) + LZ4 + disk txn per
    // column → multi-100ms hitch on every OpenMenu / EnterGameList after sun tables.
    if (sizeX <= 0 || sizeY <= 0 || sizeZ <= 0) return false;
    if (!storage_ || !storage_->IsOpen()) {
        if (!OpenStorage(path, true)) return false;
    }

    // Drain deferred leave-strip blobs first (same EXP1 objects as SaveColumn).
    while (!pendingBlobSaves_.empty()) {
        PendingBlobSave blob = std::move(pendingBlobSaves_.back());
        pendingBlobSaves_.pop_back();
        if (blob.bytes.empty()) continue;
        EnsureChunkBuffers();
        const int raw = ChunkDataSize();
        if ((int)blob.bytes.size() < raw) continue;
        const int bound = LZ4CompressBound(raw) + 0x10;
        if ((int)compressed_.size() < bound) compressed_.assign((size_t)bound, 0);
        const int n = LZ4Compress((const char*)blob.bytes.data(),
                                 (char*)compressed_.data() + 0x10, raw);
        uint8_t* h = compressed_.data();
        int32_t wxi = blob.worldX, wzi = blob.worldZ, fl = 0, cn = n;
        std::memcpy(h + 0, &wxi, 4);
        std::memcpy(h + 4, &wzi, 4);
        std::memcpy(h + 8, &fl, 4);
        std::memcpy(h + 12, &cn, 4);
        storage_->WriteObject(EncodeWorldPos(blob.worldX, blob.worldZ),
                              compressed_.data(), n + 0x10);
    }

    const int rxCount = (sizeX + 15) / 16;
    const int rzCount = (sizeZ + 15) / 16;
    EnsureColumnsSize();
    const bool txn = storage_->BeginTransaction();
    for (int rz = 0; rz < rzCount; ++rz) {
        for (int rx = 0; rx < rxCount; ++rx) {
            if (!IsColumnModified(rx, rz)) continue;
            if (!SaveColumn(rx, rz, /*useTransaction=*/false)) {
                if (txn) storage_->CancelTransaction();
                return false;
            }
        }
    }
    if (txn && !storage_->CommitTransaction()) {
        storage_->CancelTransaction();
        return false;
    }
    return true;
}

bool GridData::LoadWorld(const char* path) {
    if (!OpenStorage(path, false)) {
        FILE* fp = std::fopen(path, "rb");
        if (!fp) return false;
        char magic[4];
        if (std::fread(magic, 1, 4, fp) != 4 || magic[0] != 'E' || magic[1] != 'L' ||
            magic[2] != 'W' || magic[3] != '1') {
            std::fclose(fp);
            return false;
        }
        int hdr[6];
        if (std::fread(hdr, sizeof(int), 6, fp) != 6) {
            std::fclose(fp);
            return false;
        }
        originX = hdr[0];
        originY = hdr[1];
        originZ = hdr[2];
        sizeX = hdr[3];
        sizeY = hdr[4];
        sizeZ = hdr[5];
        size_t n = (size_t)sizeX * (size_t)sizeY * (size_t)sizeZ;
        cellTypes.assign(n, 0);
        cellStates.assign(n, 0);
        if (std::fread(cellTypes.data(), 1, n, fp) != n) {
            std::fclose(fp);
            return false;
        }
        std::fread(cellStates.data(), sizeof(unsigned short), n, fp);
        std::fclose(fp);
        SetLogicalWorldBounds(originX, originY, originZ, originX + sizeX, originY + sizeY,
                              originZ + sizeZ);
        streamingWorld_ = false;
        ScheduleAllLiquidsDirty();
        meshesDirty_ = true;
        return true;
    }

    // Header object is EXPS GameHeader blob (magic 0x53505845).
    // Layout matches Game::SaveGameHeader / 3rd-party GameHeader.
    uint8_t raw[256];
    int hdrSize = (int)sizeof(raw);
    if (!storage_->BeginTransaction()) return false;
    bool got = storage_->GetHeaderObject(raw, hdrSize) && hdrSize >= 28;
    storage_->CancelTransaction();
    if (!got) return false;

    uint32_t magic = 0;
    std::memcpy(&magic, raw, 4);
    int sizeY = 128, minX = 0, minZ = 0, maxX = 128, maxZ = 128;
    float posX = 0.f, posY = 64.f, posZ = 0.f;
    if (magic == 0x53505845u && hdrSize >= 0x50) {
        // EXPS: +0x14 sizeY, +0x18 minX, +0x1c minZ, +0x20 maxX, +0x24 maxZ
        // +0x4c position[3]
        std::memcpy(&sizeY, raw + 0x14, 4);
        std::memcpy(&minX, raw + 0x18, 4);
        std::memcpy(&minZ, raw + 0x1c, 4);
        std::memcpy(&maxX, raw + 0x20, 4);
        std::memcpy(&maxZ, raw + 0x24, 4);
        if (hdrSize >= 0x58) {
            std::memcpy(&posX, raw + 0x4c, 4);
            std::memcpy(&posY, raw + 0x50, 4);
            std::memcpy(&posZ, raw + 0x54, 4);
        }
    } else if (hdrSize >= 24) {
        // Legacy host int[6/8] bounds (older RE builds)
        int* hdr = (int*)raw;
        minX = hdr[0]; sizeY = hdr[4] > 0 ? hdr[4] : 128;
        minZ = hdr[2];
        maxX = hdr[0] + hdr[3];
        maxZ = hdr[2] + hdr[5];
        posX = (float)((minX + maxX) / 2);
        posZ = (float)((minZ + maxZ) / 2);
        posY = (float)sizeY * 0.5f;
    } else {
        return false;
    }
    if (sizeY < 16) sizeY = 128;
    if (maxX <= minX) maxX = minX + 128;
    if (maxZ <= minZ) maxZ = minZ + 128;

    // Binary / kiloblocks: block Y is [0, sizeY) — WorldToCell uses wy as local
    // index with no -64 origin. Entity bounds may extend to [-64, sizeY+64] for
    // fall/fly clamp only; grid originY must stay 0 or every column (and the
    // player pose from EXPS) is shifted ~65 blocks vs original saves.
    const int oy = 0;
    logicalMinX_ = minX;
    logicalMinY_ = 0;
    logicalMinZ_ = minZ;
    logicalMaxX_ = maxX;
    logicalMaxY_ = sizeY;
    logicalMaxZ_ = maxZ;
    worldMin = Vector((float)logicalMinX_, (float)logicalMinY_, (float)logicalMinZ_);
    worldMax = Vector((float)logicalMaxX_, (float)logicalMaxY_, (float)logicalMaxZ_);

    // Draw-distance hint from Play (sizeX/Z before this call).
    int ddSX = sizeX > 0 ? sizeX : 128;
    int ddSZ = sizeZ > 0 ? sizeZ : 128;
    int rsy = sizeY;
    if (rsy < 16) rsy = 128;

    // Logical bounds must be set before PlaceResidentWindow.
    logicalMinX_ = minX;
    logicalMinY_ = 0;
    logicalMinZ_ = minZ;
    logicalMaxX_ = maxX;
    logicalMaxY_ = sizeY;
    logicalMaxZ_ = maxZ;
    worldMin = Vector((float)minX, 0.f, (float)minZ);
    worldMax = Vector((float)maxX, (float)sizeY, (float)maxZ);

    int rsx = 0, rsz = 0, ox = 0, oz = 0;
    PlaceResidentWindow(ddSX, ddSZ, posX, posZ, rsx, rsz, ox, oz);
    streamingWorld_ = ((maxX - minX) > rsx) || ((maxZ - minZ) > rsz);
    AllocateResident(rsx, rsy, rsz, ox, oy, oz);

    // Re-apply logical (AllocateResident only touches origin/size arrays).
    logicalMinX_ = minX;
    logicalMinY_ = 0;
    logicalMinZ_ = minZ;
    logicalMaxX_ = maxX;
    logicalMaxY_ = sizeY;
    logicalMaxZ_ = maxZ;
    worldMin = Vector((float)logicalMinX_, (float)logicalMinY_, (float)logicalMinZ_);
    worldMax = Vector((float)logicalMaxX_, (float)logicalMaxY_, (float)logicalMaxZ_);
    streamingWorld_ = ((maxX - minX) > sizeX) || ((maxZ - minZ) > sizeZ);

    const int rxCount = (sizeX + 15) / 16;
    const int rzCount = (sizeZ + 15) / 16;
    EnsureColumnsSize(); // world keys stamped from origin at AllocateResident
    for (int rz = 0; rz < rzCount; ++rz) {
        for (int rx = 0; rx < rxCount; ++rx) {
            // Missing objects stay air until Game sets streamGen + FillMissing.
            LoadColumn(rx, rz, ColumnWorldX(rx, rz), ColumnWorldZ(rx, rz));
        }
    }
    meshesDirty_ = true;
    return true;
}

void GridData::SetLogicalWorldBounds(int minX, int minY, int minZ, int maxX, int maxY, int maxZ) {
    logicalMinX_ = minX;
    logicalMinY_ = minY;
    logicalMinZ_ = minZ;
    logicalMaxX_ = maxX;
    logicalMaxY_ = maxY;
    logicalMaxZ_ = maxZ;
    worldMin = Vector((float)minX, (float)minY, (float)minZ);
    worldMax = Vector((float)maxX, (float)maxY, (float)maxZ);
}

// ---------------------------------------------------------------------------
// PlaceResidentWindow — single source of truth for size + origin.
//
// kiloblocks Game::ApplyGraphicsSettings / GridData::Restore / SetView:
//   resident = min(DD_table, worldExtent)
//   origin   = centre on focus, then clamp into [worldMin, worldMax - size]
//   when size >= worldExtent → origin = worldMin (no sliding, grid == world)
//
// The old bug was: resident := DD always, streaming only if world > DD, and
// origin player-centred without covering the full world. Result for 128³:
// half the real world left RAM; the other half of the window stuck past EXPS
// max and became placeable "outside" terrain.
// ---------------------------------------------------------------------------
void GridData::PlaceResidentWindow(int ddSX, int ddSZ, float focusX, float focusZ,
                                   int& outSX, int& outSZ, int& outOX, int& outOZ) const {
    int sx = ddSX;
    int sz = ddSZ;
    if (sx < 16) sx = 16;
    if (sz < 16) sz = 16;
    if (sx > 192) sx = 192;
    if (sz > 192) sz = 192;
    sx = (sx + 15) & ~15;
    sz = (sz + 15) & ~15;

    const int worldW = (logicalMaxX_ > logicalMinX_) ? (logicalMaxX_ - logicalMinX_) : 0;
    const int worldD = (logicalMaxZ_ > logicalMinZ_) ? (logicalMaxZ_ - logicalMinZ_) : 0;

    // Never larger than the logical world (kiloblocks min(s.x, maxX-minX)).
    if (worldW > 0 && sx > worldW) sx = worldW;
    if (worldD > 0 && sz > worldD) sz = worldD;
    // Keep region alignment without growing past the world again.
    if (sx >= 16) sx &= ~15; else sx = 16;
    if (sz >= 16) sz &= ~15; else sz = 16;
    if (worldW > 0 && sx > worldW) sx = worldW;
    if (worldD > 0 && sz > worldD) sz = worldD;
    if (sx < 16) sx = 16;
    if (sz < 16) sz = 16;

    int ox = ((int)std::floor(focusX) - sx / 2) & ~15;
    int oz = ((int)std::floor(focusZ) - sz / 2) & ~15;

    if (worldW > 0) {
        if (worldW <= sx) {
            // Full world in RAM — origin fixed at logical min (window does not move).
            ox = logicalMinX_;
        } else {
            if (ox < logicalMinX_) ox = logicalMinX_ & ~15;
            if (ox + sx > logicalMaxX_) ox = (logicalMaxX_ - sx) & ~15;
        }
    }
    if (worldD > 0) {
        if (worldD <= sz) {
            oz = logicalMinZ_;
        } else {
            if (oz < logicalMinZ_) oz = logicalMinZ_ & ~15;
            if (oz + sz > logicalMaxZ_) oz = (logicalMaxZ_ - sz) & ~15;
        }
    }

    outSX = sx;
    outSZ = sz;
    outOX = ox;
    outOZ = oz;
}

bool GridData::IsResidentWindowValid() const {
    if (logicalMaxX_ <= logicalMinX_ || logicalMaxZ_ <= logicalMinZ_)
        return true; // bounds not set yet
    const int worldW = logicalMaxX_ - logicalMinX_;
    const int worldD = logicalMaxZ_ - logicalMinZ_;
    // Window larger than world ⇒ phantom exterior (old root bug).
    if (sizeX > worldW || sizeZ > worldD)
        return false;
    // Window sticks past EXPS min/max ⇒ missing real columns + editable void.
    if (originX < logicalMinX_ || originZ < logicalMinZ_)
        return false;
    if (originX + sizeX > logicalMaxX_ || originZ + sizeZ > logicalMaxZ_)
        return false;
    // When the world fits exactly, origin must be pinned (no player-centre drift).
    if (sizeX == worldW && originX != logicalMinX_)
        return false;
    if (sizeZ == worldD && originZ != logicalMinZ_)
        return false;
    return true;
}

void GridData::AllocateResident(int sx, int sy, int sz, int ox, int oy, int oz) {
    if (sx < 16) sx = 16;
    if (sy < 16) sy = 16;
    if (sz < 16) sz = 16;
    sx = (sx + 15) & ~15;
    sz = (sz + 15) & ~15;
    originY = oy;
    sizeX = sx;
    sizeY = sy;
    sizeZ = sz;
    SetWindow(ox, oz); // originX/Z + base/ring/bias (kiloblocks)
    size_t n = (size_t)sx * (size_t)sy * (size_t)sz;
    cellTypes.assign(n, 0);
    cellStates.assign(n, 0);
    aux4000L0_.assign((n >> 4) + 1, 0);
    aux4000L1_.assign((n >> 8) + 1, 0);
    aux4000L2_.assign((n >> 12) + 1, 0);
    aux4000L3_.assign((n >> 16) + 1, 0);
    columns_.clear();
    EnsureColumnsSize(); // stamps worldX/Z on physical slots
    InitRegions();
    meshesDirty_ = true;
}

bool GridData::ResizeResidentWindow(int newSX, int newSY, int newSZ,
                                    float focusX, float focusZ) {
    // Change only the in-RAM window. Logical world + column storage stay intact.
    if (newSX < 16) newSX = 16;
    if (newSY < 16) newSY = 16;
    if (newSZ < 16) newSZ = 16;
    newSX = (newSX + 15) & ~15;
    newSZ = (newSZ + 15) & ~15;
    if (newSY > 256) newSY = 256;

    // 1) Persist columns that actually hold terrain/edits. Saving all-air strips
    // that were only zeroed while waiting for ProcessStreaming writes empty EXP1
    // objects; later LoadColumn "succeeds" and never regenerates → permanent void
    // holes, especially after rapid draw-distance toggles.
    if (storage_ && sizeX >= 16 && sizeZ >= 16 && sizeY > 0) {
        const int rxCount = sizeX / 16;
        const int rzCount = sizeZ / 16;
        for (int rz = 0; rz < rzCount; ++rz) {
            for (int rx = 0; rx < rxCount; ++rx) {
                if (IsColumnModified(rx, rz)) {
                    SaveColumn(rx, rz);
                    continue;
                }
                bool anySolid = false;
                const int wx = ColumnWorldX(rx, rz);
                const int wz = ColumnWorldZ(rx, rz);
                for (int lz = 0; lz < 16 && !anySolid; ++lz)
                    for (int lx = 0; lx < 16 && !anySolid; ++lx)
                        for (int ly = 0; ly < sizeY; ++ly) {
                            int idx = CoordToIndex(wx + lx, originY + ly, wz + lz);
                            if (idx >= 0 && cellTypes[(size_t)idx] != 0) {
                                anySolid = true;
                                break;
                            }
                        }
                if (anySolid)
                    SaveColumn(rx, rz);
            }
        }
    }
    pendingLoads_.clear();
    pendingSaves_.clear();
    // Leave blobs reference RAW cells of the *old* window — must be written
    // before we drop the storage remap. Format unchanged (EXP1 WriteObject).
    while (!pendingBlobSaves_.empty() && storage_) {
        PendingBlobSave blob = std::move(pendingBlobSaves_.back());
        pendingBlobSaves_.pop_back();
        if (blob.bytes.empty()) continue;
        EnsureChunkBuffers();
        const int raw = ChunkDataSize();
        if ((int)blob.bytes.size() < raw) continue;
        const int bound = LZ4CompressBound(raw) + 0x10;
        if ((int)compressed_.size() < bound) compressed_.assign((size_t)bound, 0);
        const int n = LZ4Compress((const char*)blob.bytes.data(),
                                 (char*)compressed_.data() + 0x10, raw);
        uint8_t* h = compressed_.data();
        int32_t wxi = blob.worldX, wzi = blob.worldZ, fl = 0, cn = n;
        std::memcpy(h + 0, &wxi, 4);
        std::memcpy(h + 4, &wzi, 4);
        std::memcpy(h + 8, &fl, 4);
        std::memcpy(h + 12, &cn, 4);
        storage_->WriteObject(EncodeWorldPos(blob.worldX, blob.worldZ),
                              compressed_.data(), n + 0x10);
    }
    pendingBlobSaves_.clear();
    storeTypes_.clear();
    storeStates_.clear();

    // 2) New origin centred on focus, clamped to logical bounds when streaming
    const int oy = originY; // keep vertical origin (terrain height band)
    int sy = newSY;
    // Prefer existing height band when it already matches the world
    if (sizeY > 0 && (logicalMaxY_ - logicalMinY_) == sizeY)
        sy = sizeY;
    else if (logicalMaxY_ > logicalMinY_)
        sy = logicalMaxY_ - logicalMinY_;
    if (sy < 16) sy = newSY;

    // Single placement path (min(DD, world) + clamped origin).
    int placedSX = 0, placedSZ = 0, newOx = 0, newOz = 0;
    PlaceResidentWindow(newSX, newSZ, focusX, focusZ, placedSX, placedSZ, newOx, newOz);
    newSX = placedSX;
    newSZ = placedSZ;
    const int newOy = (logicalMaxY_ > logicalMinY_) ? logicalMinY_ : oy;

    AllocateResident(newSX, sy, newSZ, newOx, newOy, newOz);

    // 3) Restore logical world AABB (AllocateResident does not touch these)
    if (logicalMaxX_ > logicalMinX_) {
        worldMin = Vector((float)logicalMinX_, (float)logicalMinY_, (float)logicalMinZ_);
        worldMax = Vector((float)logicalMaxX_, (float)logicalMaxY_, (float)logicalMaxZ_);
        streamingWorld_ = (logicalMaxX_ - logicalMinX_ > sizeX) ||
                          (logicalMaxZ_ - logicalMinZ_ > sizeZ);
    }

    // 4) Fill window from storage / generator — never leave permanent air holes
    const int rxCount = sizeX / 16;
    const int rzCount = sizeZ / 16;
    EnsureColumnsSize();
    SetBatchFlag(1);
    for (int rz = 0; rz < rzCount; ++rz) {
        for (int rx = 0; rx < rxCount; ++rx) {
            const int wx = ColumnWorldX(rx, rz);
            const int wz = ColumnWorldZ(rx, rz);
            if (logicalMaxX_ > logicalMinX_) {
                if (wx < logicalMinX_ || wx >= logicalMaxX_ ||
                    wz < logicalMinZ_ || wz >= logicalMaxZ_)
                    continue;
            }
            if (!LoadColumn(rx, rz, wx, wz)) {
                if (streamGenFn_) {
                    streamGenFn_(streamGenUser_, *this, wx, wz, wx + 16, wz + 16);
                    if (storage_)
                        SaveColumn(rx, rz);
                }
            } else if (streamGenFn_) {
                bool anySolid = false;
                const int ys[] = { sizeY / 4, sizeY / 2, (sizeY * 3) / 4, sizeY > 0 ? sizeY - 1 : 0 };
                for (int si = 0; si < 4 && !anySolid; ++si) {
                    int ly = ys[si];
                    if (ly < 0 || ly >= sizeY) continue;
                    for (int lz = 0; lz < 16 && !anySolid; lz += 4)
                        for (int lx = 0; lx < 16 && !anySolid; lx += 4) {
                            int idx = CoordToIndex(wx + lx, originY + ly, wz + lz);
                            if (idx >= 0 && cellTypes[(size_t)idx] != 0)
                                anySolid = true;
                        }
                }
                if (!anySolid) {
                    streamGenFn_(streamGenUser_, *this, wx, wz, wx + 16, wz + 16);
                    if (storage_)
                        SaveColumn(rx, rz);
                }
            }
            SyncHierarchyColumn(rx, rz);
            MarkColumnAndNeighborsDirty(wx, wz);
        }
    }
    SetBatchFlag(0);
    SyncHierarchyFromStates();
    ScheduleAllLiquidsDirty();
    meshesDirty_ = true;
    return true;
}

void GridData::SyncHierarchyColumn(int rx, int rz) {
    const int wx0 = ColumnWorldX(rx, rz);
    const int wz0 = ColumnWorldZ(rx, rz);
    for (int lz = 0; lz < 16; ++lz) {
        for (int ly = 0; ly < sizeY; ++ly) {
            for (int lx = 0; lx < 16; ++lx) {
                const int idx = CoordToIndex(wx0 + lx, originY + ly, wz0 + lz);
                if (idx < 0 || idx >= (int)cellStates.size()) continue;
                if (cellStates[(size_t)idx] & STATE_BIT_4000)
                    UpdateHierarchy4000(idx, true);
            }
        }
    }
}

void GridData::MarkColumnAndNeighborsDirty(int worldX, int worldZ) {
    // New column + XZ face neighbours. Neighbour remesh is required so water
    // corner heights / WaterNeedFace see both sides of the chunk seam.
    MarkRegionDirty(worldX, 0, worldZ);
    MarkRegionDirty(worldX - 16, 0, worldZ);
    MarkRegionDirty(worldX + 16, 0, worldZ);
    MarkRegionDirty(worldX, 0, worldZ - 16);
    MarkRegionDirty(worldX, 0, worldZ + 16);
}

int GridData::FillMissingResidentColumns(bool saveToStorage) {
    if (!streamGenFn_ || sizeX < 16 || sizeZ < 16 || sizeY <= 0) return 0;
    EnsureColumnsSize();
    int filled = 0;
    SetBatchFlag(1);
    // Iterate WORLD columns covering the resident window (same as StampColumnWorldCoords).
    // Never treat physical rx as "window index" — ring slot ≠ origin+rx*16.
    for (int wz = originZ; wz < originZ + sizeZ; wz += 16) {
        for (int wx = originX; wx < originX + sizeX; wx += 16) {
            const int rx = WorldToColumnRx(wx);
            const int rz = WorldToColumnRz(wz);
            ChunkColumn& c = ColumnAt(rx, rz);
            // Stamp this window column into the physical slot (ring-correct).
            if (c.worldX != wx || c.worldZ != wz) {
                c.worldX = wx;
                c.worldZ = wz;
            }
            if (logicalMaxX_ > logicalMinX_) {
                if (wx < logicalMinX_ || wx >= logicalMaxX_ ||
                    wz < logicalMinZ_ || wz >= logicalMaxZ_)
                    continue;
            }
            c.pending = false;
            // Prefer disk when present, but all-air objects (saved from a
            // still-pending stream strip) must be regenerated.
            if (storage_)
                LoadColumn(rx, rz, wx, wz);
            bool anySolid = false;
            for (int lz = 0; lz < 16 && !anySolid; ++lz) {
                for (int lx = 0; lx < 16 && !anySolid; ++lx) {
                    for (int ly = 0; ly < sizeY; ++ly) {
                        int idx = CoordToIndex(wx + lx, originY + ly, wz + lz);
                        if (idx < 0) continue;
                        if (cellTypes[(size_t)idx] != 0) {
                            anySolid = true;
                            break;
                        }
                    }
                }
            }
            if (anySolid) {
                SyncHierarchyColumn(rx, rz);
                UpdateBorderVariables(rx, rz);
                continue;
            }
            streamGenFn_(streamGenUser_, *this, wx, wz, wx + 16, wz + 16);
            if (saveToStorage && storage_)
                SaveColumn(rx, rz);
            SyncHierarchyColumn(rx, rz);
            UpdateBorderVariables(rx, rz);
            MarkColumnAndNeighborsDirty(wx, wz);
            ++filled;
        }
    }
    SetBatchFlag(0);
    if (filled > 0) {
        SyncHierarchyFromStates();
        meshesDirty_ = true;
    }
    return filled;
}

int GridData::ProcessStreaming(int budget, float dirX, float dirZ) {
    (void)budget;
    // Hard cap: at most one column load/gen OR one deferred save per call.
    // Crossing a chunk boundary queues a strip of pendingLoads_; draining
    // 2 gens + 2 LZ4 saves + 5×N mesh slabs in one frame was the remaining hitch.
    int done = 0;

    // 1) One load / generate (visible holes first)
    if (!pendingLoads_.empty()) {
        PendingColumn pc = pendingLoads_.front();
        pendingLoads_.erase(pendingLoads_.begin());
        // Prefer slot recorded at queue time; fall back to world→local.
        int rx = pc.rx, rz = pc.rz;
        if (rx < 0 || rz < 0 || rx * 16 >= sizeX || rz * 16 >= sizeZ) {
            rx = WorldToColumnRx(pc.worldX);
            rz = WorldToColumnRz(pc.worldZ);
        }
        if (rx >= 0 && rz >= 0 && rx * 16 < sizeX && rz * 16 < sizeZ
            && pc.worldX >= logicalMinX_ && pc.worldX < logicalMaxX_
            && pc.worldZ >= logicalMinZ_ && pc.worldZ < logicalMaxZ_) {
            // Skip if slot was remapped away from this world (stale queue entry).
            if (ColumnWorldX(rx, rz) != pc.worldX || ColumnWorldZ(rx, rz) != pc.worldZ) {
                SetColumnPending(rx, rz, false);
                ++done;
                return done;
            }
            bool needGen = !LoadColumn(rx, rz, pc.worldX, pc.worldZ);
            if (!needGen && streamGenFn_ && sizeY > 0) {
                bool anySolid = false;
                const int ySamples[] = { sizeY / 4, sizeY / 2, (sizeY * 3) / 4,
                                         sizeY > 0 ? sizeY - 1 : 0 };
                for (int si = 0; si < 4 && !anySolid; ++si) {
                    int ly = ySamples[si];
                    if (ly < 0 || ly >= sizeY) continue;
                    for (int lz = 0; lz < 16 && !anySolid; lz += 4)
                        for (int lx = 0; lx < 16 && !anySolid; lx += 4) {
                            int idx = CoordToIndex(pc.worldX + lx, originY + ly, pc.worldZ + lz);
                            if (idx >= 0 && cellTypes[(size_t)idx] != 0)
                                anySolid = true;
                        }
                }
                if (!anySolid) needGen = true;
            }
            if (needGen && streamGenFn_) {
                SetBatchFlag(1);
                streamGenFn_(streamGenUser_, *this, pc.worldX, pc.worldZ,
                             pc.worldX + 16, pc.worldZ + 16);
                SetBatchFlag(0);
                SyncHierarchyColumn(rx, rz);
                PendingColumn savePc;
                savePc.rx = rx;
                savePc.rz = rz;
                savePc.worldX = pc.worldX;
                savePc.worldZ = pc.worldZ;
                pendingSaves_.push_back(savePc);
                MarkColumnModified(rx, rz);
            }
            SetColumnPending(rx, rz, false);
            {
                // Expand limits then re-evaluate hidden (kiloblocks InitRegions path)
                unsigned flags = UpdateBorderVariables(rx, rz);
                (void)flags;
                // Neighbour light/mesh seams when border expanded (UpdateNewInside analogue)
                const int wx = pc.worldX, wz = pc.worldZ;
                if (flags & 1) MarkRegionDirty(wx + 16, 0, wz);
                if (flags & 8) MarkRegionDirty(wx - 16, 0, wz);
                if (flags & 4) MarkRegionDirty(wx, 0, wz + 16);
                if (flags & 0x20) MarkRegionDirty(wx, 0, wz - 16);
                ChunkColumn& col = ColumnAt(rx, rz);
                col.hidden = IsHiddenPhysical(rx, rz) ? 1 : 0;
            }
            MarkColumnAndNeighborsDirty(pc.worldX, pc.worldZ);
            // Content is present only now — light was zeroed at SetView/Rebase.
            streamedLightCols_.push_back({pc.worldX, pc.worldZ});
        }
        ++done;
        return done; // never gen+save same frame
    }

    // 2) One deferred leave-strip blob: RAW cells → LZ4 → WriteObject (EXP1 format)
    if (!pendingBlobSaves_.empty()) {
        PendingBlobSave blob = std::move(pendingBlobSaves_.back());
        pendingBlobSaves_.pop_back();
        if (storage_ && !blob.bytes.empty()) {
            EnsureChunkBuffers();
            const int raw = ChunkDataSize();
            if ((int)blob.bytes.size() >= raw) {
                const int bound = LZ4CompressBound(raw) + 0x10;
                if ((int)compressed_.size() < bound) compressed_.assign((size_t)bound, 0);
                const int n = LZ4Compress((const char*)blob.bytes.data(),
                                         (char*)compressed_.data() + 0x10, raw);
                uint8_t* h = compressed_.data();
                int32_t wxi = blob.worldX, wzi = blob.worldZ, fl = 0, cn = n;
                std::memcpy(h + 0, &wxi, 4);
                std::memcpy(h + 4, &wzi, 4);
                std::memcpy(h + 8, &fl, 4);
                std::memcpy(h + 12, &cn, 4);
                storage_->WriteObject(EncodeWorldPos(blob.worldX, blob.worldZ),
                                      compressed_.data(), n + 0x10);
            }
        }
        ++done;
        return done;
    }

    // 3) One deferred save (generated columns still in resident window)
    if (!pendingSaves_.empty()) {
        PendingColumn pc = pendingSaves_.back();
        pendingSaves_.pop_back();
        int rx = pc.rx, rz = pc.rz;
        if (rx < 0 || rz < 0 || rx * 16 >= sizeX || rz * 16 >= sizeZ) {
            rx = WorldToColumnRx(pc.worldX);
            rz = WorldToColumnRz(pc.worldZ);
        }
        if (rx >= 0 && rz >= 0 && rx * 16 < sizeX && rz * 16 < sizeZ
            && ColumnWorldX(rx, rz) == pc.worldX && ColumnWorldZ(rx, rz) == pc.worldZ)
            SaveColumn(rx, rz);
        ++done;
    }
    // After stream work: update hide/show (kiloblocks ProcessChunk)
    ProcessColumnVisibility(dirX, dirZ);
    return done;
}

bool GridData::SetView(float worldX, float worldZ, float dirX, float dirZ) {
    // kiloblocks SetView + SetWindow (GridDataChunk.cpp): pure PosMod ring.
    // Physical slot for world W is always PosMod(W, size)>>4 — overlap keeps
    // cells without memmove; leave/enter is by world AABB comparison.
    (void)dirX; (void)dirZ; // enter-scan order reserved; visibility uses them in Process*
    // Nearest column origin of the camera (kiloblocks NearestChunk)
    viewX_ = ((int)std::floor(worldX)) & ~15;
    viewZ_ = ((int)std::floor(worldZ)) & ~15;
    if (!streamingWorld_ || !storage_) return false;
    if (!pendingLoads_.empty()) return false; // drain first (kiloblocks pendingChunks_)

    int rsx = sizeX, rsz = sizeZ;
    if (rsx < 16 || rsz < 16) return false;

    int placedSX = 0, placedSZ = 0, newOx = 0, newOz = 0;
    PlaceResidentWindow(rsx, rsz, worldX, worldZ, placedSX, placedSZ, newOx, newOz);
    if (placedSX != rsx || placedSZ != rsz) return false;
    if (newOx == originX && newOz == originZ) return false;

    const int oldOx = originX;
    const int oldOz = originZ;
    const int oldX1 = oldOx + rsx;
    const int oldZ1 = oldOz + rsz;
    const int newX1 = newOx + rsx;
    const int newZ1 = newOz + rsz;
    const int rxCount = (rsx + 15) / 16;
    const int rzCount = (rsz + 15) / 16;
    const int dColX = (newOx - oldOx) / 16;
    const int dColZ = (newOz - oldOz) / 16;

    EnsureColumnsSize();

    // 1) Leave strip: snapshot modified columns still at old window (world key).
    for (int rz = 0; rz < rzCount; ++rz) {
        for (int rx = 0; rx < rxCount; ++rx) {
            ChunkColumn& col = ColumnAt(rx, rz);
            if (col.worldX == 0x7fffffff) continue;
            const int wx = col.worldX, wz = col.worldZ;
            if (wx >= newOx && wx < newX1 && wz >= newOz && wz < newZ1)
                continue; // still in new window
            if (col.modified) {
                chunkWorldX_ = wx;
                chunkWorldZ_ = wz;
                CopyRegionsToChunk(rx, rz);
                EnsureChunkBuffers();
                PendingBlobSave blob;
                blob.worldX = wx;
                blob.worldZ = wz;
                blob.bytes = chunk_;
                pendingBlobSaves_.push_back(std::move(blob));
            }
            ClearColumnCells(rx, rz);
            col.modified = false;
            col.pending = false;
            col.hidden = 1;
            col.worldX = 0x7fffffff;
            col.worldZ = 0x7fffffff;
        }
    }
    pendingSaves_.clear();

    // 2) SetWindow — origin/base/ring/bias (no cell memmove).
    SetWindow(newOx, newOz);
    // kiloblocks SetView: wipe limits to 0xff; re-expand as overlap/enter columns settle
    if (!rowLimits_.empty()) std::fill(rowLimits_.begin(), rowLimits_.end(), (uint8_t)0xff);
    if (!colLimits_.empty()) std::fill(colLimits_.begin(), colLimits_.end(), (uint8_t)0xff);
    const bool hasOverlap = (std::abs(dColX) < rxCount && std::abs(dColZ) < rzCount);

    // 3) Keep overlap meta; queue enter columns at physical PosMod slots.
    pendingLoads_.clear();
    for (int wz = newOz; wz < newZ1; wz += 16) {
        for (int wx = newOx; wx < newX1; wx += 16) {
            const int rx = WorldToColumnRx(wx);
            const int rz = WorldToColumnRz(wz);
            ChunkColumn& col = ColumnAt(rx, rz);
            const bool wasInOld = (wx >= oldOx && wx < oldX1 && wz >= oldOz && wz < oldZ1);
            if (wasInOld && col.worldX == wx && col.worldZ == wz) {
                col.pending = false;
                UpdateBorderVariables(rx, rz);
                col.hidden = IsHiddenPhysical(rx, rz) ? (uint8_t)1 : (uint8_t)0;
                continue; // overlap — cells already in physical slot
            }
            // Entering (or stale slot): clear + load/gen
            if (col.worldX != wx || col.worldZ != wz) {
                if (col.worldX != 0x7fffffff && col.modified) {
                    // Different world still in this physical slot (should have left)
                    chunkWorldX_ = col.worldX;
                    chunkWorldZ_ = col.worldZ;
                    CopyRegionsToChunk(rx, rz);
                    EnsureChunkBuffers();
                    PendingBlobSave blob;
                    blob.worldX = col.worldX;
                    blob.worldZ = col.worldZ;
                    blob.bytes = chunk_;
                    pendingBlobSaves_.push_back(std::move(blob));
                }
                ClearColumnCells(rx, rz);
            }
            col.worldX = wx;
            col.worldZ = wz;
            col.modified = false;
            col.pending = true;
            col.hidden = 1; // kiloblocks: enter starts hidden until ProcessChunk shows
            PendingColumn pc;
            pc.rx = rx;
            pc.rz = rz;
            pc.worldX = wx;
            pc.worldZ = wz;
            pendingLoads_.push_back(pc);
        }
    }

    // Restamp region WORLD identity on physical slots (mesh key = r.x/r.z).
    regionOriginRx_ = (originX & ~15) >> 4;
    regionOriginRz_ = (originZ & ~15) >> 4;
    dirtyRegionIndices_.clear();
    dirtyRegions_.clear();
    if ((int)regions_.size() != regionCountX_ * regionCountZ_ ||
        regionCountX_ != (sizeX + 15) / 16 || regionCountZ_ != (sizeZ + 15) / 16) {
        InitRegions();
    } else {
        // Clear all, then stamp window coverage (overlap keeps mesh via world key in GL)
        for (size_t i = 0; i < regions_.size(); ++i) {
            regions_[i].Init(0x7fffffff, 0, 0x7fffffff);
            regions_[i].active() = 0;
            regions_[i].dirty() = 0;
        }
        for (int wz = newOz; wz < newZ1; wz += 16) {
            for (int wx = newOx; wx < newX1; wx += 16) {
                const int prx = WorldToColumnRx(wx);
                const int prz = WorldToColumnRz(wz);
                Region& r = regions_[(size_t)prz * (size_t)regionCountX_ + (size_t)prx];
                r.Init(wx, 0, wz);
                r.active() = 1;
                r.dirty() = 0;
            }
        }
    }

    {
        const float fx = worldX, fz = worldZ;
        showQueue_.clear();
    showHead_ = 0;
    std::sort(pendingLoads_.begin(), pendingLoads_.end(),
                  [fx, fz](const PendingColumn& a, const PendingColumn& b) {
                      float ax = (float)(a.worldX + 8) - fx;
                      float az = (float)(a.worldZ + 8) - fz;
                      float bx = (float)(b.worldX + 8) - fx;
                      float bz = (float)(b.worldZ + 8) - fz;
                      return (ax * ax + az * az) < (bx * bx + bz * bz);
                  });
    }

    if (hasOverlap && (dColX != 0 || dColZ != 0)) {
        if (dColX > 0) {
            const int seamWx = newOx + (rxCount - 1 - std::abs(dColX)) * 16;
            for (int wz = newOz; wz < newZ1; wz += 16)
                MarkRegionDirty(seamWx, 0, wz);
        } else if (dColX < 0) {
            const int seamWx = newOx + std::abs(dColX) * 16;
            for (int wz = newOz; wz < newZ1; wz += 16)
                MarkRegionDirty(seamWx, 0, wz);
        }
        if (dColZ > 0) {
            const int seamWz = newOz + (rzCount - 1 - std::abs(dColZ)) * 16;
            for (int wx = newOx; wx < newX1; wx += 16)
                MarkRegionDirty(wx, 0, seamWz);
        } else if (dColZ < 0) {
            const int seamWz = newOz + std::abs(dColZ) * 16;
            for (int wx = newOx; wx < newX1; wx += 16)
                MarkRegionDirty(wx, 0, seamWz);
        }
    }

    return true;
}

bool GridData::GenerateWorldStreamingFn(ColumnGenFn fn, void* user, int centerX, int centerZ,
                                        int residentSX, int residentSY, int residentSZ) {
    if (!fn || !storage_ || !storage_->IsOpen()) return false;
    if (logicalMaxX_ <= logicalMinX_ || logicalMaxZ_ <= logicalMinZ_) return false;

    const int y0 = logicalMinY_;
    const int y1 = logicalMaxY_;
    const int sy = y1 - y0;
    streamingWorld_ = true;

    // Generate column-by-column into a tiny resident grid, then SaveColumn
    for (int wz = logicalMinZ_; wz < logicalMaxZ_; wz += 16) {
        for (int wx = logicalMinX_; wx < logicalMaxX_; wx += 16) {
            AllocateResident(16, sy > 0 ? sy : 128, 16, wx, y0, wz);
            SetBatchFlag(1);
            fn(user, *this, wx, wz, wx + 16, wz + 16);
            SetBatchFlag(0);
            if (!SaveColumn(0, 0)) return false;
        }
    }

    // Place window around center and load
    int rsx = residentSX > 0 ? residentSX : 128;
    int rsy = residentSY > 0 ? residentSY : (sy > 0 ? sy : 128);
    int rsz = residentSZ > 0 ? residentSZ : 128;
    int ox = (centerX - rsx / 2) & ~15;
    int oz = (centerZ - rsz / 2) & ~15;
    AllocateResident(rsx, rsy, rsz, ox, y0, oz);
    const int rxCount = (sizeX + 15) / 16;
    const int rzCount = (sizeZ + 15) / 16;
    EnsureColumnsSize();
    for (int rz = 0; rz < rzCount; ++rz)
        for (int rx = 0; rx < rxCount; ++rx)
            LoadColumn(rx, rz, ColumnWorldX(rx, rz), ColumnWorldZ(rx, rz));
    SyncHierarchyFromStates();
    ScheduleAllLiquidsDirty();
    meshesDirty_ = true;
    return true;
}
