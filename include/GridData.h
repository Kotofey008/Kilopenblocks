#pragma once
#include "Vector.h"
#include "StorageFile.h"
#include <cstdint>
#include <vector>
#include <utility>
#include <string>
#include <memory>

// Evidence from symbols + disassembly:
// - SetCell(x, y, z, unsigned char type, unsigned short state)
// - Separate SetState(int, unsigned short)
// - FillCells / FillState for ranges
// - Region nested class (Init(int,int,int), Update, AddMesh, Draw, Free)
// - Chunk intermediate (CopyChunkToRegions / CopyRegionsToChunk)
// - LeavesQuality stored at offset +0xec (default 2)
// - MeshBuffer at +0x90, CellStateBuffer
// - World bounds from start.scene: WorldSizeMin/Max
// Exact packing of type+state per cell and region size (possible 16^3) still partially open;
// 0xa4 (164) appears as structure stride in InitRegions.

// Binary layout recovered from TracePoint writes to result (edi):
//   +0x00 float t / distance fraction along ray
//   +0x04 float hitPos.z (interpolated)
//   +0x08 float hitPos.y
//   +0x0c float hitPos.x
//   +0x10 int  cellIndex (linear)
//   +0x14 int  face / flags
//   +0x18 int  cellX (world)
//   +0x1c int  cellY
//   +0x20 int  cellZ
//   +0x24 int  0 (padding / unused)
//
// Binary face enum (GetAddingPosition jumptable @ 0x99320 + BoxLineSegIntersect):
//   0 = XP (+X face of cell → place offset x+1)
//   1 = YP (+Y face of cell → place offset y+1)
//   2 = ZP (+Z face of cell → place offset z+1)
//   3 = XN (−X face of cell → place offset x−1)
//   4 = YN (−Y face of cell → place offset y−1)
//   5 = ZN (−Z face of cell → place offset z−1)
// Confirmed: slab merge uses face==1 (YP) / face==4 (YN); GetDirectionMarker
// compares face to 0/1/2/3/4/5 with the same numbering.
struct GridDataTraceResult {
    bool hit = false;
    int cellX = 0, cellY = 0, cellZ = 0;
    int cellIndex = -1;     // linear index when available
    int face = -1;          // binary: 0=XP 1=YP 2=ZP 3=XN 4=YN 5=ZN
    float distance = 0.f;   // t along ray (0..1 of segment or absolute)
    Vector hitPos;
    unsigned char blockType = 0;
    void Clear() {
        hit = false; face = -1; distance = 0.f;
        cellX = cellY = cellZ = 0; cellIndex = -1; blockType = 0;
        hitPos = Vector();
    }
};


// GridData::Material — 34 bytes (0x22).
// Material::Init @ 0x98640, LoadMaterials @ 0x987d0 (blocks.txt via MtlDescFileName).
// Allocation: InitMaterials sets +0xe0=0x100, +0xe8 = new byte[0x2200].
//
// blocks.txt columns → fields (ParseString 29 ints, exact from decomp):
//   Index → slot
//   S-Index → +0x20 (int16); invalid → 0xffff
//   Uxp Vxp Uyp Vyp Uzp Vzp Uxn Vxn Uyn Vyn Uzn Vzn
//     → +0x0c..+0x11 U (XP YP ZP XN YN ZN), +0x12..+0x17 V
//   BH  → +0x00 after BMT gating (and may drive +0x03/+0x04)
//   BMT → +0x01 class 0..0x0a (NeedFace / IsFlowAllowed jump key)
//   MBI → +0x02 (clamp 0..6)
//   SAU → +0x05 (!=0)
//   Col → +0x06 (!=0)
//   All → +0x07 (!=0)
//   UVR → +0x08
//   XT YT ZT → +0x09 +0x0a +0x0b
//   W H → +0x18 +0x19 (clamp 0..16)
//   L   → +0x1a
//   FTL FTW → +0x1b +0x1c (flow perm base; IsFlowAllowed uses +0x1b+FlowType)
//
// Post-process by class (+0x01):
//   0 + height<0xe: +0x03=height, +0x04=((0x10-height)>>1)-1
//   6: +0x03=8, +0x04=3
//   10: +0x03=2, +0x04=6
#pragma pack(push, 1)
struct Material {
    uint8_t raw[0x22];
    uint8_t height() const { return raw[0x00]; }       // BH-derived
    uint8_t prop01() const { return raw[0x01]; }       // BMT class
    uint8_t prop02() const { return raw[0x02]; }       // MBI
    uint8_t waterBase() const { return raw[0x03]; }    // derived / water
    uint8_t waterCompanion() const { return raw[0x04]; }
    bool sau() const { return raw[0x05] != 0; }
    bool col() const { return raw[0x06] != 0; }        // collision / solid-ish
    bool allFaces() const { return raw[0x07] != 0; }
    uint8_t uvr() const { return raw[0x08]; }
    uint8_t xt() const { return raw[0x09]; }
    uint8_t yt() const { return raw[0x0a]; }
    uint8_t zt() const { return raw[0x0b]; }
    uint8_t uFace(int face) const { return raw[0x0c + (face % 6)]; }
    uint8_t vFace(int face) const { return raw[0x12 + (face % 6)]; }
    uint8_t sizeW() const { return raw[0x18]; }
    uint8_t sizeH() const { return raw[0x19]; }
    uint8_t sizeL() const { return raw[0x1a]; }
    // kiloblocks: lightFlags=FTL (+0x1b), flowFlags=FTW (+0x1c).
    // Water IsFlowAllowed uses flowFlags for ALL axes; light uses lightFlags.
    uint8_t lightFlags() const { return raw[0x1b]; }
    uint8_t flowFlags() const { return raw[0x1c]; }
    uint8_t flowPerm(int /*flowType*/) const {
        // Prefer FTW; fall back to FTL so air (both=1) still works.
        return raw[0x1c] ? raw[0x1c] : raw[0x1b];
    }
    bool allowsLiquid() const { return flowFlags() != 0 || lightFlags() != 0; }
    int16_t selIndex() const {
        return (int16_t)(raw[0x20] | (raw[0x21] << 8));
    }
    void initDefault(int index) {
        // Material::Init(this, 0, 0, (short)index)
        for (int i = 0; i < 0x22; ++i) raw[i] = 0;
        raw[0x00] = 0x10;
        raw[0x04] = 0x07;
        raw[0x06] = 0x01;
        // Air (index 0): FTL/FTW = 1 so liquids can enter empty cells before/without LoadMaterials
        if (index == 0) {
            raw[0x06] = 0; // col = 0 (not solid)
            raw[0x1b] = 1;
            raw[0x1c] = 1;
        }
        raw[0x1e] = (uint8_t)(index & 0xff);
        raw[0x1f] = (uint8_t)((index >> 8) & 0xff);
        raw[0x20] = 0xff;
        raw[0x21] = 0xff;
    }
};
#pragma pack(pop)
static_assert(sizeof(Material) == 0x22, "Material must be 34 bytes");


class GridData {
public:
    enum class LeavesQuality : int { Off = 0, Fast = 1, Fancy = 2 }; // binary Game strings

    // Binary GridData::Region stride 0xa4 (164). Confirmed layout fragments:
    //   +0x00 / +0x04 = 0x7fffffff (Init)
    //   +0x08 / +0x0c / +0x10 = region coords (Init args)
    //   +0x18 / +0x19 = flags written in Region::Update (mesh-gen path)
    //   +0x1e = region active (FindFirstUsedCell tests)
    //   +0x1f = dirty (SetCell stores 1; Region::Update rebuilds then clears)
    //   +0x90 = MeshBuffer (cleared in Region::Update before AddMesh)
    // Host keeps GPU/CPU mesh payloads in GLApplication::regionMeshes_;
    // this struct owns the binary control flags + XZ identity.
    struct Region {
        int unknown0 = 0x7fffffff; // +0x00
        int unknown1 = 0x7fffffff; // +0x04
        int x = 0;                 // +0x08 world/region X
        int y = 0;                 // +0x0c
        int z = 0;                 // +0x10 world/region Z
        uint8_t pad14_[0x0e] = {}; // +0x14 .. +0x21 (covers +0x18,+0x19,+0x1e,+0x1f)
        // Accessors for confirmed flag bytes inside pad
        uint8_t& flag18() { return pad14_[0x18 - 0x14]; }
        uint8_t& flag19() { return pad14_[0x19 - 0x14]; }
        uint8_t& active() { return pad14_[0x1e - 0x14]; } // +0x1e
        uint8_t& dirty()  { return pad14_[0x1f - 0x14]; } // +0x1f
        const uint8_t& dirty() const { return pad14_[0x1f - 0x14]; }
        const uint8_t& active() const { return pad14_[0x1e - 0x14]; }
        void Init(int rx, int ry, int rz);
        void Free();
    };
    static constexpr int kRegionStride = 0xa4;
    static constexpr int kRegionSize = 16;

    GridData();
    ~GridData();

    // Core write (observed signature)
    void SetCell(int x, int y, int z, unsigned char type, unsigned short state);
    void SetState(int cellIndex, unsigned short state); // observed
    void FillCells(int x0, int y0, int z0, int x1, int y1, int z1, unsigned char type);
    void FillCells(int x0, int y0, int z0, int x1, int y1, int z1, unsigned char type, unsigned short state);
    void FillState(int x0, int y0, int z0, int x1, int y1, int z1, unsigned short state);

    // Binary IsUnderwater @ 0x7b350 — fluid at position. Partial recovery: water-type cell.
    bool IsUnderwater(const Vector& pos) const;
    // Binary OnLadder @ 0x7b090 / kiloblocks: body AABB vs ladder selection box.
    // outNormal = wall outward normal of the first ladder hit (climb-into-wall).
    bool OnLadder(const Vector& feet, const Vector& bodySize, const Vector& offset,
                  Vector* outNormal = nullptr) const;
    // Trace / interaction (binary-recovered)
    // FindFirstUsedCell @ 0x79dd0 — outFace from BoxLineSegIntersect against
    // GetCellCollisionBoxArray AABBs (not DDA step axis). Binary writes face
    // to param_4; TracePoint copies it to result+0x14.
    bool FindFirstUsedCell(const Vector& from, const Vector& to, float& outT,
                           int& outCellIndex, int& outFace);
    bool IsHidden(int regionCoordA, int regionCoordB) const;
    void TracePoint(const Vector& from, const Vector& to, GridDataTraceResult& result, void* entity);
    // GetAddingPosition @ 0x99240 — neighbour cell, or same cell + full type when
    // stacking matching partial BH slabs (FullHeightBlockVariant merge).
    bool GetAddingPosition(const GridDataTraceResult& tr, unsigned char blockType,
                           int& outCellIndex, unsigned char& outFace,
                           unsigned char* outType = nullptr);
    bool IsPossibleToAdd(const GridDataTraceResult& tr, unsigned char blockType, int flags,
                         const Vector* playerPos = nullptr, const Vector* playerSize = nullptr,
                         const Vector* playerLook = nullptr);
    // FullHeightBlockVariant @ 0x98f20 — BMT0 + height!=0x10 → find UV-matching height==0x10 type
    bool FullHeightBlockVariant(unsigned char partialType, unsigned char* outFullType) const;
    // SAU (+0x05): ConfigureState place-mode gate (binary).
    bool ComputeSauPlaceFlag(unsigned char blockType, int cellIndex) const;
    // =========================================================================
    // SELF-MADE EXTENSION (not in binary .so — intentional):
    // Visible SAU fall: one cell down per TickSau step so motion is stepwise,
    // not an instant multi-cell teleport. Gate rules still follow ConfigureState
    // (mat[+0x05], Sand/Gravel 0x18/0x19, support = type below != 0).
    // DO NOT remove in "match binary" cleanups without explicit user request.
    // =========================================================================
    void ScheduleSauCheck(int worldX, int worldY, int worldZ);
    void TickSau(int dtMs, int periodMs = 100, int maxSteps = 32);
    // Material S-Index (+0x20 short) → cell type; binary MtlSelIndexToCell @ 0x98ed0
    unsigned char MtlSelIndexToCell(int selIndex) const;
    int CellToMtlSelIndex(unsigned char cellType) const;
    // Highest S-Index+1 (binary GridData+0xe4) — palette page wrap bound
    int MaxSelIndex() const { return maxSelIndex_; }
    unsigned short ConfigureState(const GridDataTraceResult& tr, unsigned char blockType, const Vector& lookDir);
    bool PlaceBlock(const GridDataTraceResult& tr, unsigned char blockType,
                    const Vector* playerPos = nullptr, const Vector* playerSize = nullptr,
                    const Vector* playerLook = nullptr);
    bool BreakBlock(const GridDataTraceResult& tr);
    // ConfigureAirState @ 0x99af0 — state for breaking: SetLiquidState merge then |0xC000
    void ConfigureAirState(int cellIndex, unsigned short& outState);
    // kiloblocks SetLiquidState — OR liquid bits from cell into outState if placeType FTW
    void MergeLiquidFromCell(unsigned char placeType, unsigned short& outState, int cellIndex) const;
    // Wake liquid neighbours after place/waterlog (SpreadWater/Lava + 0x4000)
    void ScheduleLiquidAfterPlace(int wx, int wy, int wz, unsigned short state);
    // After gen/load: OR 0x4000 on every cell that already holds liquid bits so
    // UpdateWater sees worldgen lava/water (states often lack the dirty bit).
    void ScheduleAllLiquidsDirty();
    // kiloblocks LavaBurns — leaves/flowers/cane/grass etc. destroyed by lava → type 0
    static bool LavaBurns(unsigned char type);
    void GetCellSelectionBox(int cellIndex, Vector& outMin, Vector& outMax);
    // GetCellCollisionBoxArray @ 0x8xx — up to 4 world-space AABBs for physics.
    // Returns count written to outMins/outMaxs (arrays of size >= 4).
    // 0 = no collision (air, water, plants, Col=0, …).
    struct CellAabb { Vector mn; Vector mx; };
    int GetCellCollisionBoxArray(int cellIndex, CellAabb* out, int maxOut) const;
    // True if material has collision (Col flag) and is not a pure decoration class.
    bool CellHasCollision(int cellIndex) const;
    // ActivateCell @ 0xa1a60 — cellIndex linear. Type-swap pairs (torch/furnace/…)
    // or open-bit toggle (door/trapdoor/gate BMT 7/9/10). Returns true if modified.
    bool ActivateCell(int cellIndex, const Vector* viewDir = nullptr);
    // GridData::IsActiveCell @ 0xa1a20 — jump table type-0x11 .. type-0x52.
    // True only for 18 types recovered from the table:
    // 17,18,34,35,39,40,44,45,67..71,78..82.
    bool IsActiveCellType(unsigned char blockType) const;
    void Invalidate();
    void MarkModifiedRegions();
    // Public: Game marks resident columns after LoadWorld / Generate so meshes rebuild.
    void MarkColumnAndNeighborsDirty(int worldX, int worldZ);
    bool MeshesDirty() const { return meshesDirty_; }
    void ClearMeshesDirty() { meshesDirty_ = false; }
    void UpdateWater(int maxSteps = 64);

    // Debug: same-tick multi-hop liquid cascade (instant flood). Default off —
    // release path is one hop per waterPeriod_ (200 ms), binary/kiloblocks cadence.
    // Wire to future debug-menu screen; see docs/DEBUG.md.
    void SetDebugInstantLiquid(bool on) { debugInstantLiquid_ = on; }
    bool IsDebugInstantLiquid() const { return debugInstantLiquid_; }

    // Binary liquid pipeline (UpdateWaterState @ 0xa1040):
    //   UpdateOneWaterState → queue 0xFE SpreadWater / 0xFF SpreadLava / SetCell
    //   Spread* mark-only receive gates; SetCell applies state.
    void UpdateOneWaterState(int x, int y, int z);
    void SpreadWater(int x, int y, int z, int srcLevel);
    void SpreadLava(int x, int y, int z, int srcLevel);
    bool WaterThresholdTest(int fromIdx, int toIdx, int levelHint) const;
    unsigned short FindFlow(int x, int y, int z, int cellIdx, int maxDepth);
    // GetWaterBlockHeight @ 0x8b4a0 — height units 0..0x80
    int GetWaterBlockHeight(int x, int y, int z, int dx = 0, int dz = 0) const;
    // GetWaterFlowDirection @ binary — returns -1 (still) or 0..15 flow sector
    int GetWaterFlowDirection(int x, int y, int z) const;
    Vector GetWaterFlowDirectionVec(const Vector& p) const;
    // InitMaterials @ 0x98720 / LoadMaterials @ 0x987d0 (blocks.txt)
    bool InitMaterials();
    bool LoadMaterials(const char* path);
    const Material* GetMaterial(int type) const;
    // Water height helpers (Material::Min/MaxWaterHeight @ 0x86b70 / 0x86c70)
    // matProp01 = material+0x01, matProp03 = material+0x03 (base height)

    // FlowType / LiquidType — used by IsFlowAllowed* and UpdateWaterState (binary enums).
    // FlowType indexes material permission byte at mat+0x1b+flowType.
    enum FlowType : int {
        FlowXP = 0, FlowXN = 1, FlowYP = 2, FlowYN = 3, FlowZP = 4, FlowZN = 5
    };
    // IsFlowAllowed* @ 0x851a0… — water/liquid uses FTW (flowFlags).
    // Returns 0 (blocked) or open mask (0xff / partial nibble); callers use bitwise &.
    int IsFlowAllowed(int cellIndex, FlowType flow) const;
    // kiloblocks FLOW_LIGHT path: same geometry tables as water, but flags = FTL (lightFlags).
    // lightFlags==0 → opaque (no light through any face). Used by sky height + light BFS.
    int IsLightFlowAllowed(int cellIndex, FlowType flow) const;

    static int MinWaterHeight(unsigned char matProp01, unsigned char matProp03, unsigned short state);
    static int MaxWaterHeight(unsigned char matProp01, unsigned char matProp03, unsigned short state);

    LeavesQuality GetLeavesQuality() const;
    void SetLeavesQuality(LeavesQuality q);
    // Binary GridData::Resize(int,int,int,int,int,int,int) @ 0x81fb0
    bool Resize(int minX, int minY, int minZ, int maxX, int maxY, int maxZ, int flags);
    void Store();   // @ 0xa3770 — snapshot before resize
    void Restore(const Vector& playerPos); // @ 0xa4d50
    void InvalidateLighting(); // @ 0x798f0
    int GetViewDistanceCells() const { return viewDistanceCells_; }
    void SetViewDistanceCells(int v) {
        viewDistanceCells_ = v;
        drawDistance_ = v > 0 ? v : 64;
    }
    int GetDrawDistance() const { return drawDistance_; }
    bool IsColumnHidden(int rx, int rz) const;
    bool IsColumnHiddenWorld(int worldX, int worldZ) const;
    uint8_t GetColumnHidden(int rx, int rz) const;
    void ProcessColumnVisibility(float dirX, float dirZ);
    // World key of physical column slot (ring); safe for Game/GL
    int ColumnWorldX(int rx, int rz) const;
    int ColumnWorldZ(int rx, int rz) const;

    // Bounds (from scene Globals)
    Vector worldMin{-576.f, -64.f, -576.f};
    Vector worldMax{576.f, 192.f, 576.f};

    // Storage (original uses multiple parallel arrays at fixed offsets;
    // current vectors approximate types@+0x74 and states@+0x78).
    // Full layout (light maps, region refcounts, dirty counters at +0x230..+0x288)
    // is only partially recovered; see docs/AUDIT.md and SetCell notes.
    std::vector<unsigned char> cellTypes;   // type per cell  (orig +0x74)
    std::vector<unsigned short> cellStates; // state per cell (orig +0x78)
    // Hierarchical occupancy for STATE_BIT_4000 (orig +0x260..+0x278 family)
    // L0 = >>4, L1 = >>8, L2 = >>12, L3 = >>16
    std::vector<uint8_t> aux4000L0_, aux4000L1_, aux4000L2_, aux4000L3_;
    void UpdateHierarchy4000(int cellIndex, bool bitOn);
    int sizeX = 0, sizeY = 0, sizeZ = 0;     // dims used for index (orig +0x44 / +0x50 related)
    int originX = 0, originY = 0, originZ = 0; // winX0/winZ0 (window min in world)
    // Kiloblocks ring (GridDataChunk SetWindow): physical = PosMod(world, size).
    // base* = world of ring-0; ring*0/1 = PosMod of window edges; bias kept as
    // PosMod(origin, size) for LightMap sync and legacy LocalToPhysical callers.
    int baseX_ = 0, baseZ_ = 0;
    int ringX0_ = 0, ringZ0_ = 0, ringX1_ = 0, ringZ1_ = 0;
    int biasX_ = 0, biasZ_ = 0;
    // materials at binary +0xe8; capacity +0xe0 (=256)
    std::vector<Material> materials;
    int materialCount = 0;
    int maxSelIndex_ = 0; // binary +0xe4
    // Liquid command queue: type 0xFE=SpreadWater, 0xFF=SpreadLava, else SetCell type
    struct LiquidCmd {
        int x, y, z;
        unsigned char type;   // 0xFE / 0xFF / cell type for SetCell
        unsigned short state; // level for Spread*, full state for SetCell
    };
    std::vector<LiquidCmd> liquidQueue_;
    void QueueLiquidCmd(int x, int y, int z, unsigned char type, unsigned short state);
    void FlushLiquidQueue(int& stepsLeft);

    bool meshesDirty_ = true;
    // Light dirty one-shot (MCPE path)
    bool lightDirty_ = false;
    int lightDirtyMinX_ = 0, lightDirtyMinY_ = 0, lightDirtyMinZ_ = 0;
    int lightDirtyMaxX_ = 0, lightDirtyMaxY_ = 0, lightDirtyMaxZ_ = 0;

    LeavesQuality leavesQuality_ = LeavesQuality::Fancy; // +0xec default 2
    int viewDistanceCells_ = 64; // binary GridData +0x22c (from draw-distance table)
    // Store() snapshot for Resize/Restore (binary 0xa3770 / 0xa4d50)
    std::vector<unsigned char> storeTypes_;
    std::vector<unsigned short> storeStates_;
    int storeOriginX_ = 0, storeOriginY_ = 0, storeOriginZ_ = 0;
    int storeSizeX_ = 0, storeSizeY_ = 0, storeSizeZ_ = 0;
    // Bias at Store() — physical layout of storeTypes_/storeStates_.
    int storeBiasX_ = 0, storeBiasZ_ = 0;

    // Region array: PHYSICAL ring slots (same as columns_) — index =
    //   (PosMod(worldZ,sizeZ)>>4) * regionCountX_ + (PosMod(worldX,sizeX)>>4)
    // Region.x/z hold current WORLD column origin; after SetWindow they track the
    // world identity of that physical slot (kiloblocks-style).
    std::vector<Region> regions_;
    int regionOriginRx_ = 0; // unused for lookup (compat); kept for debug dumps
    int regionOriginRz_ = 0;
    int regionCountX_ = 0;
    int regionCountZ_ = 0;
    // +0xf0 batch/generation flag: when non-zero, neighbour SetState |0xC000 skipped
    uint8_t batchFlag_ = 0; // binary this+0xf0

    // SELF-MADE SAU fall queue (see TickSau). Key = packed world cell.
    std::vector<int> sauPending_; // cell indices pending one-step fall
    int sauClockMs_ = 0;
    int sauDeadlineMs_ = 0;

    // UpdateWaterState schedule (binary GridData +0x2d0..+0x2dc):
    //   +0x2d4 period (200), +0x2d8 next deadline, +0x2dc long deadline
    // Gate: if now < +0x2d8 → entire UpdateWaterState returns; else +0x2d8 = now+period
    int waterPeriod_ = 200;          // +0x2d4
    int waterDeadline_ = 0;          // +0x2d8
    int waterLongDeadline_ = 0;      // +0x2dc
    int waterClockMs_ = 0;           // accumulated scene time (ms) for gate
    uint8_t waterWasDue_ = 0;        // +0x2d0 setle result
    bool lavaTick_ = false;         // +0x2d1: true when long deadline fires (period*8)
    // Debug instant liquid: while UpdateWater runs, SetState that raises 0x4000
    // pushes into waterWakeQueue_ for same-tick cascade. Default off.
    bool debugInstantLiquid_ = false;
    bool waterUpdateActive_ = false;
    std::vector<int> waterWakeQueue_;
    // Hierarchical scan resume (aux4000*) — avoid restarting from 0 every tick.
    int waterScanCursor_ = 0;

    void InitRegions();
    Region* GetRegionByWorld(int worldX, int worldZ);
    const Region* GetRegionByWorld(int worldX, int worldZ) const;
    Region* GetRegionByIndex(int rx, int rz);
    void MarkRegionDirty(int worldX, int worldY, int worldZ);
    bool IsRegionDirtyWorld(int worldX, int worldZ) const;
    bool AnyRegionDirty() const { return !dirtyRegionIndices_.empty(); }
    // Collect up to maxOut dirty XZ regions (world-aligned origins); does NOT clear.
    int CollectDirtyRegions(int* outOx, int* outOz, int maxOut) const;
    void ClearRegionDirtyAt(int worldOx, int worldOz);
    void ClearAllRegionDirty();

    // One-shot light rebuild (SetCell). EnsureRegionMeshes consumes once — never
    // re-run full light BFS every dirty-mesh frame (that destroyed FPS).
    void NoteLightDirty(int x, int y, int z, int radius = 15);
    bool ConsumeLightDirty();
    bool PeekLightDirty() const { return lightDirty_; }
    bool GetLightDirtyAABB(int& minX, int& minY, int& minZ,
                           int& maxX, int& maxY, int& maxZ) const;
    // Rebuild hierarchical 0x4000 maps from cellStates (post-gen / after bulk PutCell).
    void SyncHierarchyFromStates();
    void SetBatchFlag(uint8_t v) { batchFlag_ = v; }
    uint8_t GetBatchFlag() const { return batchFlag_; }
    // Advance water clock and run UpdateWaterState only when binary deadline fires.
    void TickWater(int deltaMs, int maxSteps);

    // Sparse index of dirty regions (flat index into regions_[]). Authority is still
    // region.dirty (+0x1f); this list avoids O(regionCount) scans every frame.
    std::vector<int> dirtyRegionIndices_;

    // Legacy compatibility
    struct RegionKey {
        int rx, ry, rz;
        bool operator==(const RegionKey& o) const { return rx==o.rx && ry==o.ry && rz==o.rz; }
    };
    std::vector<RegionKey> dirtyRegions_;
    void ClearDirtyRegions() { ClearAllRegionDirty(); dirtyRegions_.clear(); }

    // Observed state bit masks from SetCell / SetState disassembly
    // --- Liquid state (binary world model, NOT material type 5) ---
    // AddGrassAndWater: type=0, state=0x2000
    // AddLiquidSource(LiquidType==0): type=0, state=0xe000  (water source)
    // AddLiquidSource(LiquidType!=0): type=0, state=0xc3c0  (lava source)
    // AddOrDeleteBlock place type5 → type=0, state=0xc3c0 (lava!)
    // Material id 5 in blocks.txt is a hidden UV/icon row (S-Index -1); never used
    // by natural generation. Flowing water keeps type=0 and packs level in bits 10-12.
    static constexpr unsigned short STATE_BIT_2000 = 0x2000;   // fluid (water) flag
    static constexpr unsigned short STATE_BIT_3C0  = 0x03C0;   // lava / logged liquid nibble
    static constexpr unsigned short STATE_BIT_4000 = 0x4000;
    static constexpr unsigned short STATE_MASK_BFFF = 0xBFFF;
    static constexpr unsigned short STATE_LIQUID_ANY = 0x3FC0; // any liquid present
    static constexpr unsigned short STATE_LEVEL_MASK = 0x1C00;
    static constexpr unsigned short STATE_LEVEL_SHIFT = 10;
    static constexpr unsigned short WATER_FILL_STATE   = 0x2000; // lake fill
    static constexpr unsigned short WATER_SOURCE_STATE = 0xE000; // 0xC000|0x2000
    static constexpr unsigned short LAVA_SOURCE_STATE  = 0xC3C0; // 0xC000|0x03C0

    // LiquidType @ AddWaterFace / AddLiquidSource
    enum LiquidType : int { LiquidWater = 0, LiquidLava = 1 };

    static bool HasLiquidState(unsigned short st) { return (st & STATE_LIQUID_ANY) != 0; }
    static bool IsWaterFluidState(unsigned short st) { return (st & STATE_BIT_2000) != 0; }
    static bool IsLavaFluidState(unsigned short st) {
        return (st & STATE_BIT_3C0) != 0 && (st & STATE_BIT_2000) == 0;
    }
    static int LiquidLevel(unsigned short st) {
        return (int)((st & STATE_LEVEL_MASK) >> STATE_LEVEL_SHIFT);
    }
    // Build water state for level 0..7 (source=0). Keeps fluid bit; sources may use 0xE000.
    static unsigned short MakeWaterState(int level, bool asSource = false) {
        level = level < 0 ? 0 : (level > 7 ? 7 : level);
        if (asSource && level == 0) return WATER_SOURCE_STATE;
        return (unsigned short)(STATE_BIT_2000 | ((level & 7) << STATE_LEVEL_SHIFT));
    }
    static unsigned short MakeLavaState(int level = 0) {
        level = level < 0 ? 0 : (level > 7 ? 7 : level);
        // presence 0x3C0 must stay set even at level 0 (source)
        return (unsigned short)(0xC000 | STATE_BIT_3C0 | ((level & 7) << STATE_LEVEL_SHIFT));
    }

    // True if cell is world-liquid (air+state or any type with fluid bits). Type 5 alone
    // without liquid state is the hidden material block, not simulated water.
    bool IsLiquidCell(int x, int y, int z) const;
    bool IsWaterFluidCell(int x, int y, int z) const;
    bool IsLavaFluidCell(int x, int y, int z) const;

    void InitDimensionsFromWorldBounds();

    // =========================================================================
    // Kiloblocks-aligned resident ring (SetWindow + PosMod world)
    //
    //   window = [originX, originX+sizeX) × [originY, originY+sizeY) × [originZ, originZ+sizeZ)
    //   physical X/Z = PosMod(world, size)   — NOT (world-origin) alone
    //   column slot  = PosMod(world, size) >> 4
    //   WorldX(px)   = (px < ringX0 ? sizeX : 0) + px + baseX
    // =========================================================================

    bool IsInResidentWindow(int wx, int wy, int wz) const;
    bool WorldToLocal(int wx, int wy, int wz, int& lx, int& ly, int& lz) const;
    bool WorldToCell(int wx, int wy, int wz, int& px, int& py, int& pz) const;
    bool WorldToCell(int wx, int wy, int wz, int& px, int& py, int& pz, int& flatIndex) const;
    void CellToWorld(int flatIndex, int& wx, int& wy, int& wz) const;
    int CoordToIndex(int x, int y, int z) const;
    void IndexToWorld(int cellIndex, int& x, int& y, int& z) const;
    int LocalToPhysicalIndex(int lx, int ly, int lz) const;

    // Kiloblocks SetWindow — updates origin/base/ring/bias. No I/O.
    void SetWindow(int x0, int z0);
    int WorldXFromRing(int px) const;
    int WorldZFromRing(int pz) const;
    // Physical column indices for a world column origin (multiple of 16).
    int WorldToColumnRx(int worldX) const;
    int WorldToColumnRz(int worldZ) const;

    int BiasX() const { return biasX_; }
    int BiasZ() const { return biasZ_; }
    int BaseX() const { return baseX_; }
    int BaseZ() const { return baseZ_; }
    int RingX0() const { return ringX0_; }
    int RingZ0() const { return ringZ0_; }

    // Chunk key encoding (Ghidra EncodeWorldPos @ 0xb2300):
    // key = ((floor_div16(z)+0x8000)<<16) | (floor_div16(x)+0x8000)  — Z high, X low
    static unsigned int EncodeWorldPos(int x, int z);
    static void DecodeWorldPos(int& x, int& z, unsigned int key);

    // ChunkDataSize @ 0xb2360 = ry * 0x3000 + 0x210 (ry = sizeY/16)
    int ChunkDataSize() const;

    // EXP1 storage (StorageFile) — binary GridData storage pointer
    void SetStorage(StorageFile* storage) { storage_ = storage; }
    StorageFile* GetStorage() const { return storage_; }
    void EnsureChunkBuffers();

    // Column pack/unpack (16 × sizeY × 16) into chunk_ buffer
    void CopyRegionsToChunk(int rx, int rz);
    void CopyChunkToRegions(int rx, int rz);

    // SaveChunk @ 0xb25d0 / LoadChunk @ 0xb24b0 — LZ4 + StorageFile object
    void SaveChunk();
    bool LoadChunk(int worldX, int worldZ, bool& loaded);
    bool SaveColumn(int rx, int rz, bool useTransaction = true);
    bool LoadColumn(int rx, int rz, int worldX, int worldZ);

    // Full world via EXP1 (replaces host-only ELW1)
    bool SaveWorld(const char* path);
    bool LoadWorld(const char* path);

    bool OpenStorage(const char* path, bool createIfMissing);
    void CloseStorage();

    // Logical world bounds (disk) — may exceed resident sizeX/Y/Z
    void SetLogicalWorldBounds(int minX, int minY, int minZ, int maxX, int maxY, int maxZ);
    int LogicalMinX() const { return logicalMinX_; }
    int LogicalMaxX() const { return logicalMaxX_; }
    int LogicalMinY() const { return logicalMinY_; }
    int LogicalMaxY() const { return logicalMaxY_; }
    int LogicalMinZ() const { return logicalMinZ_; }
    int LogicalMaxZ() const { return logicalMaxZ_; }
    bool IsStreamingWorld() const { return streamingWorld_; }
    void SetStreamingWorld(bool v) { streamingWorld_ = v; }

    // Core placement (kiloblocks model):
    //   resident = min(drawDistanceTable, logicalWorldExtent)
    //   origin  = player-centred, then clamped so
    //             [origin, origin+size) ⊆ [logicalMin, logicalMax)
    //   when size == worldExtent → origin = logicalMin (window does not slide)
    // Call AFTER SetLogicalWorldBounds. Does not allocate — only computes.
    void PlaceResidentWindow(int ddSX, int ddSZ, float focusX, float focusZ,
                             int& outSX, int& outSZ, int& outOX, int& outOZ) const;

    // True iff resident window lies inside the logical world and does not exceed it.
    // False ⇒ the old bug (window sticks past EXPS min/max or is larger than world).
    bool IsResidentWindowValid() const;

    // Allocate only a resident window (already-placed size + origin)
    void AllocateResident(int sx, int sy, int sz, int ox, int oy, int oz);

    // Draw-distance change: reallocate resident window around focus; keep logical
    // bounds + column storage. Saves old columns, loads/generates the new footprint.
    // Do NOT use Resize(±table) for this — that overwrites logical worldMin/Max.
    bool ResizeResidentWindow(int newSX, int newSY, int newSZ, float focusX, float focusZ);

    // Re-center window on world XZ; flush outgoing columns, queue incoming loads.
    // Binary/kiloblocks: SetView only queues; ProcessChunk drains 1 column/frame.
    // dirX/dirZ optional look (camera forward) for enter-scan order + visibility.
    bool SetView(float worldX, float worldZ, float dirX = 0.f, float dirZ = 1.f);

    // Drain pending save/load queue. budget = max columns processed this call.
    // Returns number of columns processed. Call every frame while streaming.
    // budget columns; dir used for ProcessColumnVisibility after drain
    int ProcessStreaming(int budget = 2, float dirX = 0.f, float dirZ = 1.f);

    bool HasPendingStreaming() const {
        return !pendingLoads_.empty() || !pendingSaves_.empty()
            || !pendingBlobSaves_.empty();
    }

    // Columns whose cells were just load/gen'd (kiloblocks InitRegions → UpdateSunRays).
    // GL drains these and runs sky/block light; empty after Take.
    void TakeStreamedLightColumns(std::vector<std::pair<int,int>>& out) {
        out.swap(streamedLightCols_); // leaves streamedLightCols_ empty if out was empty
    }


    // On-demand terrain for columns missing from EXP1 (kiloblocks FillRegions).
    // When LoadColumn fails, ProcessStreaming calls this for the 16×16 strip.
    typedef void (*ColumnGenFn)(void* user, GridData& grid, int x0, int z0, int x1, int z1);
    void SetStreamGenerator(ColumnGenFn fn, void* user) {
        streamGenFn_ = fn;
        streamGenUser_ = user;
    }
    void ClearStreamGenerator() { streamGenFn_ = nullptr; streamGenUser_ = nullptr; }

    // After LoadWorld (or any path that LoadColumn-missed): fill air/missing
    // resident 16×16 columns via streamGenFn_ and optionally persist. Prevents
    // permanent void holes when EXP1 has no object for a column yet the window
    // already contains it (SetView only generates on shift, not in-place).
    int FillMissingResidentColumns(bool saveToStorage = true);

    // Pre-generate full logical world column-by-column into EXP1, then load window
    bool GenerateWorldStreamingFn(ColumnGenFn fn, void* user, int centerX, int centerZ,
                                  int residentSX, int residentSY, int residentSZ);

private:
    struct PendingColumn {
        int rx = 0, rz = 0;
        int worldX = 0, worldZ = 0;
    };

    void SyncHierarchyColumn(int rx, int rz);

    StorageFile* storage_ = nullptr;
    std::unique_ptr<StorageFile> ownedStorage_;
    std::vector<uint8_t> chunk_;
    std::vector<uint8_t> compressed_;
    int chunkWorldX_ = 0;
    int chunkWorldZ_ = 0;
    int chunkFlags_ = 0;

    int logicalMinX_ = 0, logicalMinY_ = 0, logicalMinZ_ = 0;
    int logicalMaxX_ = 0, logicalMaxY_ = 0, logicalMaxZ_ = 0;
    bool streamingWorld_ = false;

    // Deferred streaming (binary ProcessChunk / kiloblocks pendingChunks_)
    std::vector<PendingColumn> pendingSaves_;
    std::vector<PendingColumn> pendingLoads_;
    std::vector<std::pair<int,int>> streamedLightCols_; // worldX, worldZ after load/gen
    // Leave-strip snapshots: LZ4 payload ready for WriteObject (same EXP1 format).
    // Built in SetView *before* bias shift / ClearColumnCells so grid data is still
    // at old local indices; ProcessStreaming drains 1 blob/frame (no multi-column
    // disk hitch on the boundary frame itself).
    struct PendingBlobSave {
        int worldX = 0, worldZ = 0;
        std::vector<uint8_t> bytes;
    };
    std::vector<PendingBlobSave> pendingBlobSaves_;

    // Per XZ resident slot — kiloblocks ChunkColumn (world identity + flags).
    // worldX/Z = column origin in world (multiple of 16); 0x7fffffff = empty.
    // modified = needs EXP1 save; pending = queued for load/gen (ProcessStreaming).
    // hidden: 0 = shown, 1 = hidden, 2 = queued to show (kiloblocks +0x…).
    struct ChunkColumn {
        int worldX = 0x7fffffff;
        int worldZ = 0x7fffffff;
        bool modified = false;
        bool pending = false;
        uint8_t hidden = 0;
    };
    std::vector<ChunkColumn> columns_; // size = rxCount * rzCount, index = rx + rz*rxCount
    void EnsureColumnsSize();
    void StampColumnWorldCoords(); // set worldX/Z from origin for every slot
    ChunkColumn& ColumnAt(int rx, int rz);
    const ChunkColumn& ColumnAt(int rx, int rz) const;
    void MarkColumnModified(int rx, int rz);
    bool IsColumnModified(int rx, int rz) const;
    void ClearColumnModified(int rx, int rz);
    void SetColumnPending(int rx, int rz, bool pending);
    bool IsColumnPending(int rx, int rz) const;
    void ClearColumnCells(int rx, int rz); // zero 16×Y×16 physical cells
    // Prefer meta.world when assigned; else origin + rx*16 (legacy).

    // Ring edge limits (physical cell indices) — kiloblocks rowLimits_/colLimits_
    void InitRowColLimits();
    void SetRowLimits(int ringZ, int minX, int maxX);
    // kiloblocks: expand row/col limits after a column is resident; returns neighbour flags
    unsigned UpdateBorderVariables(int rx, int rz);

    ColumnGenFn streamGenFn_ = nullptr;
    void* streamGenUser_ = nullptr;

    // View / hide state (kiloblocks viewX_/viewZ_/drawDistance_/showQueue_)
    int viewX_ = 0x7fffffff;
    int viewZ_ = 0x7fffffff;
    int drawDistance_ = 64;
    std::vector<uint8_t> rowLimits_; // sizeZ*2: minX,maxX per ring z cell
    std::vector<uint8_t> colLimits_; // sizeX*2: minZ,maxZ per ring x cell
    std::vector<std::pair<int, int>> showQueue_; // physical (rx,rz) to reveal
    size_t showHead_ = 0;
    bool IsHiddenPhysical(int rx, int rz) const;
};
