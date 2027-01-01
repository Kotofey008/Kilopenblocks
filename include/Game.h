#pragma once
#include "GridData.h"
#include "Texture.h"
#include "TerrainGenerator.h"
#include "Scene.h"
#include "Entity.h"
#include "Camera.h"
#include "InputMgr.h"
#include "UIElement.h"
#include "GameUIMetrics.h"
#include "Font.h"
#include "Stream.h"
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include <map>

// Central Game class — methods recovered from symbols + UI message strings in start.scene / ui/*.txt
// Message DSL examples:
//   "Game Call UpdateDrawDistance"
//   "Game SelectPaletteItem 0"
//   "Game CreateElement"
//   "hud_* SetVisible 1"


// GameHeader layout recovered from SaveGameHeader sequential ByteOrderSerialize of 4-byte fields
// Offsets 0,4,8,0xc,0x10,0x14,0x18,... — exact field names still partial
// save%02d.dat StorageFile header object (magic EXPS). NOT a separate header_*.dat file.
struct GameHeader {
    static constexpr int kMagic = 0x53505845;  // 'EXPS'
    static constexpr int kVersion = 0x132;
    int magic = 0;
    int reserved = 0;
    int version = 0;
    int creationTime = 0;
    int modificationTime = 0;
    int sizeY = 128;
    int minX = 0, minZ = 0;
    int maxX = 0, maxZ = 0;
    int terrainType = 0;
    float groundLevel = 0.5f;
    float flyingBlocks = 0.5f;
    uint64_t seed = 0;
    int64_t timeOfDay = 0;
    int64_t timeShift = 0;
    float position[3] = {0, 0, 0};
    float xRotation = 0;
    float yRotation = 0;
    int flags = 0;
    float cloudsOffset[2] = {0, 0};
};

// Select Terrain list entry (3rd-party GameItem)
struct GameItem {
    int slot = -1;
    int size = 0;
    GameHeader header;
};

static constexpr int kNumSaveSlots = 100; // freeSlot_ == 100 → none
static constexpr uint32_t kStorageMagicEXP1 = 0x31505845u; // 'EXP1'

// game.dat (magic EXPG)
struct GameSettings {
    static constexpr int kMagic = 0x47505845;  // 'EXPG'
    static constexpr int kVersion = 0x133;
    int magic = kMagic;
    int reserved = 0;
    int version = kVersion;
    int currentGame = 100;  // 100 = none (binary)
    int gameState = 0;
    int drawDistance = 1;
    int leavesQuality = 2;
    int clouds = 1;
    int animatedWater = 1;
    int screenSize = 0;
    float sensitivity = 1.f;
};


// Uncompressed A8R8G8B8 DDS thumbnail (save%02d.dds) — matches original DDSFile path
struct ScreenshotImage {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels; // AARRGGBB top-left first
    void Clear() { width = height = 0; pixels.clear(); }
};
bool SaveDDS(const char* path, const ScreenshotImage& image);
bool LoadDDS(const char* path, ScreenshotImage& image);

class Game {
public:
    // Binary / 3rd-party: Test=0 Flat=1 Earth=2 Shore=3
    enum class TerrainType { Test = 0, Flat = 1, Earth = 2, Shore = 3, Count };
    enum class DrawDistance { Tiny = 0, Short = 1, Normal = 2, Far = 3, Count }; // binary 0..3 labels Tiny/Short/Normal/Far
    // LeavesQuality values: Off=0 Fast=1 Fancy=2 (use GridData::LeavesQuality)
    enum class GameState { Menu = 0, Playing = 1, Loading = 2, Paused = 3 };
    enum class MessagePriority { Low = 0, Normal = 1, High = 2 };

    Game();
    ~Game();

    // Lifecycle
    void InitUI();
    void ApplySceneConfigs(); // push Globals/Camera/EntityPlayerSet into runtime systems
    void InitSceneConnections();
    // forceNew: Create path — never load an existing save (stale probe / race).
    void Play(int slot, bool forceNew = false);
    // frameDt: real seconds since last Frame (capped). Physics uses fixed 0.02 substeps
    // (binary SimplePlayer::Update). Decouples movement from display refresh rate.
    void Update(float frameDt = 1.f / 60.f);
    void TryBreakBlock();
    void TryPlaceBlock(unsigned char blockType);
    // Binary EntityPlayer mode 3 → ActivateCell (E / hud_activate)
    void TryActivateBlock();
    // Crosshair hit refreshed each Update() for DrawCursor
    const GridDataTraceResult& GetCrosshairHit() const { return crosshairHit_; }
    bool HasCrosshairHit() const { return crosshairHit_.hit; }
    void SetAnimatedWater(bool on);
    FluidAnim fluidAnim;
    void SpawnPlayer();
    void OnForeground();
    void OnBackground();

    // Terrain / world
    void SelectTerrainType(TerrainType t);
    void SelectScreenSize(ScreenSizeEnum e);
    void ApplyUIMetrics();
    void UpdateTerrainType();   // from UI "Game Call UpdateTerrainType"
    void UpdateTerrainSize();                        // 0x65c90
    void UpdateTestFlyingBlocks();                   // 0x65900
    void UpdateTestGroundLevel();
    void CreateElement();       // "Game CreateElement" — create new terrain
    void EnterGameList();
    void LeaveGameList();
    // Title screen (start_ui): Select Terrain | New Terrain
    void ShowStartScreen();
    // Menu-state: keep start_ui / open sub-menu, or fall back to HUD
    void EnsureStartupWorldSelectUI();
    // After EGL context loss / ApplyUIMetrics panel reload
    void RestoreUIAfterContextRecreate();
    void UpdateGameListUI();
    void InsertGame(int a, int b);

    // Graphics / options (from UI messages) — addresses from binary
    void SelectDrawDistance(DrawDistance d);          // 0x636f0
    void UpdateDrawDistance();                       // → UpdateParameter("UpdateDrawDistance")
    void UpdateParameter(const char* name);       // 0x67210
    void SelectLeavesQuality(GridData::LeavesQuality q); // 0x638a0
    void UpdateLeavesQuality();
    void SelectClouds(bool on);                      // 0x63a20 — pending + UI
    void EnableClouds(bool on);                     // 0x63b80 — apply to Clouds objects
    void UpdateClouds();
    void SelectAnimatedWater(bool on);               // 0x63d50 — pending + UI
    void EnableAnimatedWater(bool on);              // 0x63eb0 — apply to GridModel
    void UpdateAnimatedWater();
    void ApplyGraphicsSettings();                    // 0x641b0
    void ApplyGameSettings();                        // 0x64600
    void ApplyControlsSettings();
    void ApplyTouchSensitivity(float value);                    // 0x64070
    void UpdateTimeOfDay();                          // 0x66a60
    float GetTimeOfDay() const { return timeOfDay_; }
    void SetTimeOfDay(float t) { timeOfDay_ = t; }
    void UpdateSensitivity();                        // 0x66be0
    void UpdateSkyBox();
    void UpdateTime();

    // Palette / inventory
    void SelectPaletteItem(int index);               // 0x651c0
    unsigned char GetSelectedBlockType() const;
    void SelectPalettePage(int page, int arg);       // 0x64e30
    void UpdatePaletteUI();                          // 0x74980
    void SelectNext();                               // 0x6a740 — game list
    void SelectPrev();                               // 0x6a770

    // Fly mode — 0x646c0 / 0x6b910
    void FlyModeToggle();
    void SetFlying(bool on);
    bool CloudsEnabled() const { return cloudsEnabled_; }
    bool AnimatedWaterEnabled() const { return animatedWater_; }
    DrawDistance GetDrawDistance() const { return drawDistance_; }

    // UI helpers
    void ShowElement(UISceneObject* ui, const char* name, bool visible);
    void SetText(UISceneObject* ui, const char* element, const char* text);
    void SetValue(UISceneObject* ui, const char* element, float value);
    bool GetValue(UISceneObject* ui, const char* element, float& out);
    void ShowMessage(const char* text, MessagePriority prio);
    void UpdateScreenMessages();
    void UpdateHUDUI();
    void RefreshDynamicUILabels();                              // 0x64860
    void SetUINeedFastResponse();                    // GLApplication 0x6ff50
    void FinishScreenshot();                         // Scene 0xd3e20
    void ShowProgressScreen(const char* msg);
    void HideProgressScreen();
    void EnterGameSettings();                        // 0x66e20
    void EnterControlsSettings();                    // 0x66f00
    void EnterGraphicsSettings();                    // 0x64130
    void ScreenClicked();                            // OnScreenClicked 0x69ce0
    void Create();                                   // 0x6a850 — "Game CreateElement"
    void Copy();                                     // 0x6a900 — "Game CopyElement"
    void Delete();                                   // 0x6b3c0 — "Game DeleteElement"

    // Message dispatcher — parses the scene DSL strings
    void DispatchMessage(const std::string& msg);
    void DispatchMessageList(const std::vector<std::string>& msgs);

    // Save / load (observed)
    void GetSaveName(char* out, const char* fmt, ...);
    void RemoveSaveFiles(int slot);
    void SaveGameHeader(GameHeader& hdr, class Stream& stream);
    void LoadGameHeader(GameHeader& hdr, class Stream& stream);
    void SaveGameSettings(GameSettings& settings, class Stream& stream);
    void LoadGameSettings(GameSettings& settings, class Stream& stream);
    void UpdateAndSaveGameHeader();
    void StampActiveWorldIdentity();
    // After cancelling new_terrain while Playing: put UI terrainType_/levels
    // back to the open world's EXPS so later Create is intentional and stream
    // never sees a stale UI selection (GenerateColumnRange also prefers identity).
    void RestoreActiveWorldUiIdentity();
    void UpdateAndSaveGameSettings(GameState state);
    void LoadGameSettingsFile();  // game.dat
    // Used by streaming world gen (one column range)
    void GenerateColumnRange(GridData& g, int x0, int z0, int x1, int z1, int slot);
    // GridData stream callback (C linkage shape)
    static void StreamGenThunk(void* user, GridData& grid, int x0, int z0, int x1, int z1);
    void SaveScreenshot();
    // After RenderWorld, before HUD: glReadPixels + downsample if pending
    void CaptureScreenshotIfPending(int screenW, int screenH);
    void RequestScreenshotCapture(); // open menu while playing
    bool SaveWorld(int slot);
    bool LoadWorld(int slot);


    // Accessors
    GridData& GetGrid() { return grid_; }
    EntityPlayer* GetLocalPlayer() { return playerSet_.GetLocalPlayer(); }
    EntityPlayerSet& GetPlayerSet() { return playerSet_; }
    const EntityPlayerSet& GetPlayerSet() const { return playerSet_; }
    Camera& GetCamera() { return camera_; }
    InputMgr& GetInput() { return input_; }
    UIDocument& GetHud() {
        for (auto& p : uiPanels_)
            if (p.sceneName == "hud_ui" && p.loaded) return p.doc;
        return hud_;
    }
    UIDocument& GetMenu() {
        for (auto& p : uiPanels_)
            if (p.sceneName == "menu_ui" && p.loaded) return p.doc;
        return menu_;
    }
    FontResource& GetFonts() { return fonts_; }
    bool HudLoaded() const { return hudLoaded_; }
    bool MenuLoaded() const { return menuLoaded_; }
    bool IsMenuOpen() const { return menuOpen_; }
    // True when player must pick a save (cannot dismiss to empty world).
    bool IsForcedWorldSelect() const { return forceWorldSelect_; }
    void OpenMenu();
    void CloseMenu();
    // Scan files dir for save%02d.dat; updates gameListSlots_/Count.
    int ScanSaveSlots();
    // Called from input path after InputMgr::TouchPressEvent
    void HandleTouchPress(int x, int y);
    void HandleTouchMove(int x, int y);
    void HandleTouchRelease(int x, int y);

    // UISceneObject panels from start.scene (name → document). Used by RenderHUD.
    // Visibility is panel-level (matches "menu_* SetVisible" patterns on scene object names).
    struct UIPanel {
        std::string sceneName;              // e.g. "options_ui"
        UIDocument doc;
        std::vector<std::string> clickMsgs; // ElementClickedMessage strings from start.scene
        std::vector<std::string> dragMsgs;  // ElementDraggedMessage (slider bindings)
        bool visible = false;
        bool loaded = false;
    };
    std::vector<UIPanel>& UIPanels() { return uiPanels_; }
    const std::vector<UIPanel>& UIPanels() const { return uiPanels_; }
    void SetScreenSize(int w, int h) {
        bool changed = (screenW_ != w || screenH_ != h);
        screenW_ = w; screenH_ = h;
        if (changed && w > 0 && h > 0) {
            ApplyUIMetrics();
            // Binary: look scale *= (800/width) — reapply when resolution changes
            ApplyTouchSensitivity(sensitivity_);
        }
    }
    int ScreenW() const { return screenW_; }
    int ScreenH() const { return screenH_; }
    int PalettePage() const { return palettePage_; }
    int PaletteItem() const { return paletteItem_; }
    Scene& GetScene() { return scene_; }
    const SceneGridModelConfig& GetGridModelConfig() const { return scene_.gridModel; }
    bool UseProceduralTextures() const { return useProceduralTextures_; }
    void GetWaterPlaneColor(float& r, float& g, float& b, float& a) const {
        r = waterPlaneR_; g = waterPlaneG_; b = waterPlaneB_; a = waterPlaneA_;
    }
    GameState GetState() const { return state_; }
    int GetActiveSaveSlot() const { return activeSaveSlot_; }
    int GetWorldEpoch() const { return worldEpoch_; }
    bool IsScreenshotPending() const { return screenshotPending_; }
    TerrainType GetTerrainType() const { return terrainType_; }

    // Static data observed
    static int s_WorldSizesHi[]; // size table

private:
    GridData grid_;
    Scene scene_;
    TerrainGeneratorTest genTest_;
    TerrainGeneratorFlat genFlat_;
    TerrainGeneratorEarth genEarth_;
    TerrainGeneratorShore genShore_;
    GameState state_ = GameState::Menu;
    TerrainType terrainType_ = TerrainType::Earth;
    bool screenshotPending_ = false;
    bool screenshotValid_ = false; // true only after a successful glReadPixels capture
    int screenshotSlot_ = -1; // slot the pending/last capture belongs to
    int listThumbSlot_ = -1;  // which slot listThumbTex_ currently shows (-1 = none)
    int screenshotWidth_ = 330;
    int screenshotHeight_ = 198;
    // Create() only: wait a few rendered frames, then one capture. Never during play.
    int createScreenshotFrames_ = -1;
    int screenshotBlackRetries_ = 0;
    ScreenshotImage screenshot_;
    Texture screenshotTex_; // current slot preview
    Texture listThumbTex_;  // DDS loaded for list
    float flatGroundLevel_ = 0.5f;
    float testGroundLevel_ = 0.5f;
    float testFlyingBlocks_ = 0.5f;
    int terrainSizeIndex_ = 3; // binary +0x238 — index into world-size table
    int64_t worldSeed_ = 0;    // EXPS seed; drives on-demand column gen
    // Identity of the *currently playing* save. SelectTerrainType only changes
    // terrainType_ for the new-world UI; must not rewrite EXPS of the open world.
    TerrainType activeWorldTerrainType_ = TerrainType::Earth;
    float activeWorldGroundLevel_ = 0.5f;
    float activeWorldFlyingBlocks_ = 0.5f;
    int64_t activeWorldSeed_ = 0;
    bool activeWorldIdentityValid_ = false;
    // Live EXPS header (binary header_) — position/rotation written on pause/save
    GameHeader header_;
    bool headerLoaded_ = false; // true after Play loaded EXPS from save%02d.dat
    bool forceNewWorld_ = false; // Create() → Play: ignore probe, generator spawn only
    // Applied settings (binary +0x84 / +0x88 / +0x8c / +0x8d)
    DrawDistance drawDistance_ = DrawDistance::Normal;
    GridData::LeavesQuality leavesQualityApplied_ = GridData::LeavesQuality::Fancy;
    bool cloudsEnabled_ = true;
    bool animatedWater_ = true;
    // Pending from Select* (binary +0xd30 / +0xd34 / +0xd38 / +0xd39)
    DrawDistance drawDistancePending_ = DrawDistance::Normal;
    GridData::LeavesQuality leavesQualityPending_ = GridData::LeavesQuality::Fancy;
    bool cloudsPending_ = true;
    bool animatedWaterPending_ = true;
    // Draw-distance world half-extents table @ VA 0x109e60 (GOT 0x12ce04)
    // stride 12: {x, y, z} per level 0..3
    static const int s_DrawDistanceSize[4][3];
    int paletteItem_ = 0;   // binary +0xdac (absolute S-index)
    int palettePage_ = 0;   // binary +0xdb0 (page base, multiples of 9)
    int gameListIndex_ = 0; // binary +0x1ec — selectedGame_ alias
    int gameListCount_ = 0; // gameList_.size()
    std::vector<int> gameListSlots_; // legacy slot-only list (kept in sync)
    std::vector<GameItem> gameList_; // full 3rd-party list with headers
    int freeSlot_ = kNumSaveSlots; // first unused 0..99
    int activeSaveSlot_ = 0; // binary +0x1f0 used by Create/Play
    int worldEpoch_ = 0; // bumps on every Play() so GL can drop old meshes
    bool SkipStorageHeader(FileStream& fs);
    bool LoadGameHeaderFromSaveFile(const char* path, GameHeader& out, int* outSize);
    int screenW_ = 800;
    int screenH_ = 480;
    float timeOfDay_ = 0.5f;
    float sensitivity_ = 1.f;       // binary +0x94 applied touch sens
    float pendingSensitivity_ = 1.f; // binary +0xd2c UI pending
    ScreenSizeEnum screenSizeEnum_ = ScreenSizeEnum::Phone; // binary +0x90
    GameUIMetrics uiMetrics_;
    int pendingScreenSize_ = 0;     // binary +0xd28
    bool screenSizeDirty_ = false;  // binary +0x98
    float timeMultiplier_ = 1.f; // Globals.TimeMultiplier from start.scene
    int maxTimestepMs_ = 200;    // Globals.MaxTimestep (ms); 0 = no clamp
    long long worldTimeMs_ = 0;  // Game+0x40 clock accumulator (binary UpdateTime)
    // Physics fixed-step accumulator (binary SimplePlayer::Update uses 0.02 substeps).
    float physicsAccum_ = 0.f;
    bool timeSliderApplyClock_ = false; // true only while user drags time slider
    // GridModel plane colors + procedural flag (from start.scene)
    float waterPlaneR_ = 0.f, waterPlaneG_ = 0.f, waterPlaneB_ = 0.f, waterPlaneA_ = 0.f;
    float lavaPlaneR_ = 0.f, lavaPlaneG_ = 0.f, lavaPlaneB_ = 0.f, lavaPlaneA_ = 0.f;
    bool useProceduralTextures_ = true;
    EntityPlayerSet playerSet_;
    EntityPlayer* player_ = nullptr;
    GridDataTraceResult crosshairHit_;
    Camera camera_;
    InputMgr input_;
    UIDocument hud_;
    UIDocument menu_;
    FontResource fonts_;
    bool hudLoaded_ = false;
    bool menuLoaded_ = false;
    bool menuOpen_ = false;
    // When true: select_terrain is modal — CloseMenu/LeaveGameList cannot enter void world.
    bool forceWorldSelect_ = false;
    std::vector<UIPanel> uiPanels_;
    // Touch press→release click path (binary CheckElementState 0x8000 on release)
    UIPanel* pressedPanel_ = nullptr;
    std::string pressedElementName_;
    bool touchWasDragging_ = false;

    void ParseAndRunCommand(const std::string& cmd);
    void FireElementClicked(UIPanel* panel, const std::string& elementName);
    void LoadUIPanelsFromScene();
    void SetPanelVisiblePattern(const std::string& pattern, bool visible);
    void SyncMenuOpenFromPanels();
    bool MatchNamePattern(const std::string& name, const std::string& pattern) const;
    void RunElementClickedMessage(const std::string& fullMsg);
    UIPanel* FindVisiblePanelHit(float x, float y, UIElement** outHit);
};
