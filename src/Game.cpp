#include <cerrno>
#if defined(__ANDROID__)
#include <GLES/gl.h>
#endif
#include "Game.h"
#include "Stream.h"
#include "Loc.h"
#include "GameUIMetrics.h"
#include "Assets.h"
#if defined(__ANDROID__)
#include <android/log.h>
#define GAME_LOGI(...) ((void)__android_log_print(ANDROID_LOG_INFO, "Kilopenblocks", __VA_ARGS__))
#define GAME_LOGE(...) ((void)__android_log_print(ANDROID_LOG_ERROR, "Kilopenblocks", __VA_ARGS__))
#else
#define GAME_LOGI(...) ((void)0)
#define GAME_LOGE(...) ((void)0)
#endif
#include <cmath>
#include <chrono>
#include <iostream>
#include <sstream>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <vector>
#include <map>
#include <strings.h> // strcasecmp

// Memory buffer stream for EXPS header pack/unpack (used by list UI + save)
namespace {
class MemStream : public Stream {
public:
    explicit MemStream(std::vector<uint8_t>& buf, bool writing)
        : buf_(buf), writing_(writing), pos_(0) {
        if (writing) buf_.clear();
    }
    bool IsOpen() const override { return true; }
    void Serialize(void* data, int size) override {
        if (size <= 0) return;
        if (writing_) {
            size_t n = buf_.size();
            buf_.resize(n + (size_t)size);
            std::memcpy(buf_.data() + n, data, (size_t)size);
            pos_ = (int)buf_.size();
        } else {
            if (pos_ + size > (int)buf_.size()) size = (int)buf_.size() - pos_;
            if (size > 0) std::memcpy(data, buf_.data() + pos_, (size_t)size);
            pos_ += size;
        }
    }
private:
    std::vector<uint8_t>& buf_;
    bool writing_;
    int pos_;
};
}  // namespace

// Observed static world-size table (values still approximate; symbol s_WorldSizesHi size 72)
int Game::s_WorldSizesHi[] = { 128, 256, 384, 512, 640, 768, 896, 1024, 0 };
// Binary table @ VA 0x109e60 (GOT @ 0x12ce04), stride 12, levels 0..3

// ---------------------------------------------------------------------------
// Uncompressed A8R8G8B8 DDS (binary DDSFile::Save / 3rd-party SaveDDS)
// ---------------------------------------------------------------------------
bool SaveDDS(const char* path, const ScreenshotImage& image) {
    if (!path || image.width <= 0 || image.height <= 0) return false;
    if ((int)image.pixels.size() < image.width * image.height) return false;
    uint32_t header[32] = {};
    header[0] = 0x20534444u; // "DDS "
    header[1] = 124;
    header[2] = 0x100fu;     // caps | height | width | pitch | pixelformat
    header[3] = (uint32_t)image.height;
    header[4] = (uint32_t)image.width;
    header[5] = (uint32_t)image.width * 4;
    header[19] = 32;         // pf size
    header[20] = 0x41u;      // DDPF_RGB | DDPF_ALPHAPIXELS
    header[22] = 32;         // bit count
    header[23] = 0x00ff0000u;
    header[24] = 0x0000ff00u;
    header[25] = 0x000000ffu;
    header[26] = 0xff000000u;
    header[27] = 0x1000u;    // DDSCAPS_TEXTURE
    FILE* f = std::fopen(path, "wb");
    if (!f) {
#if defined(__ANDROID__) || defined(ANDROID)
        GAME_LOGE("SaveDDS fopen FAILED path=%s errno=%d", path, errno);
#else
        (void)path;
#endif
        return false;
    }
    bool ok = std::fwrite(header, 4, 32, f) == 32;
    ok = ok && std::fwrite(image.pixels.data(), 4, (size_t)image.width * image.height, f)
                == (size_t)image.width * (size_t)image.height;
    std::fflush(f);
    std::fclose(f);
    if (!ok) {
#if defined(__ANDROID__) || defined(ANDROID)
        GAME_LOGE("SaveDDS fwrite FAILED path=%s", path);
#endif
        std::remove(path);
        return false;
    }
    return true;
}

bool LoadDDS(const char* path, ScreenshotImage& image) {
    image.Clear();
    if (!path) return false;
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    uint32_t header[32];
    if (std::fread(header, 4, 32, f) != 32 || header[0] != 0x20534444u) {
        std::fclose(f);
        return false;
    }
    const int h = (int)header[3];
    const int w = (int)header[4];
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) {
        std::fclose(f);
        return false;
    }
    const uint32_t bitCount = header[22];
    // Original Exploration Lite thumbs are often RGB565 (16 bpp). Our captures
    // are A8R8G8B8 (32 bpp). Accept both so saveNN.dds from the original loads.
    const bool is32 = (bitCount == 32);
    const bool is16 = (bitCount == 16);
    if (!is32 && !is16) {
        std::fclose(f);
        return false;
    }
    image.width = w;
    image.height = h;
    image.pixels.resize((size_t)w * (size_t)h);
    bool ok = false;
    if (is32) {
        ok = std::fread(image.pixels.data(), 4, image.pixels.size(), f) == image.pixels.size();
        if (ok && header[26] == 0) {
            for (auto& px : image.pixels) px |= 0xff000000u;
        }
    } else {
        // RGB565 (or similar 16-bit RGB) → expand to A8R8G8B8 for GL/UI.
        const size_t n = (size_t)w * (size_t)h;
        std::vector<uint16_t> packed(n);
        ok = std::fread(packed.data(), 2, n, f) == n;
        if (ok) {
            const uint32_t rMask = header[23] ? header[23] : 0xF800u;
            const uint32_t gMask = header[24] ? header[24] : 0x07E0u;
            const uint32_t bMask = header[25] ? header[25] : 0x001Fu;
            auto expand = [](uint32_t v, uint32_t mask) -> uint32_t {
                if (!mask) return 0;
                uint32_t shift = 0;
                while (((mask >> shift) & 1u) == 0u) ++shift;
                uint32_t bits = 0;
                uint32_t m = mask >> shift;
                while (m & 1u) { ++bits; m >>= 1; }
                if (bits == 0) return 0;
                const uint32_t val = (v & mask) >> shift;
                return (val * 255u) / ((1u << bits) - 1u);
            };
            for (size_t i = 0; i < n; ++i) {
                const uint32_t p = packed[i];
                const uint32_t r = expand(p, rMask);
                const uint32_t g = expand(p, gMask);
                const uint32_t b = expand(p, bMask);
                image.pixels[i] = 0xff000000u | (r << 16) | (g << 8) | b;
            }
        }
    }
    if (!ok) image.Clear();
    std::fclose(f);
    return ok && image.width > 0;
}

const int Game::s_DrawDistanceSize[4][3] = {
    {96, 128, 96},   // Tiny
    {128, 128, 128}, // Short
    {160, 128, 160}, // Normal
    {192, 128, 192}, // Far
};

// Game::s_WorldSizesLo @ RO 0x109da0 / s_WorldSizesHi @ 0x109e00 — must be visible to Play()
static const int kWorldSizeTableLo[][3] = {
    {128, 64, 128},
    {256, 64, 256},
    {512, 64, 512},
    {1024, 64, 1024},
    {2048, 64, 2048},
    {4096, 64, 4096},
};
static const int kWorldSizeTableHi[][3] = {
    {128, 128, 128},
    {256, 128, 256},
    {512, 128, 512},
    {1024, 128, 1024},
    {2048, 128, 2048},
    {4096, 128, 4096},
};
static const int kWorldSizeCount = 6;

static const int (*ActiveWorldSizeTable())[3] {
    // Binary picks Lo when GetScreenWidth() < 0x280 (640). Prefer Hi until screen known.
    (void)kWorldSizeTableLo;
    return kWorldSizeTableHi;
}

Game::Game() {
    scene_.grid = &grid_;
}

Game::~Game() {}

void Game::InitUI() {
    // Original @ 0x66350 — loads UI scene objects + HUD/menu from assets
    // start.scene FileName "Screen/ui/hud.txt" / "Screen/ui/menu.txt" → assets/ui/
    // Localize table (GLApplication::Localize @ 0x6fd50) from assets/loc/<lang>.csv
    // Language is set by GLApplication before InitUI via InitFromSystem; default en here.
    LoadGameSettingsFile();  // game.dat (EXPG)
    if (Localization::Instance().CurrentLang().empty())
        Localization::Instance().LoadLanguage("en");
    scene_.Load("scenes/start.scene");
    ApplySceneConfigs();
    ApplyTouchSensitivity(sensitivity_); // EXPG after scene (do not use scene 0.33)
    LoadUIPanelsFromScene();
    // GameUIMetrics → $buttonSize / $screenSize (Phone default)
    ApplyUIMetrics();
    RefreshDynamicUILabels();
    // Panels own the UIDocument; GetHud()/GetMenu() return panel docs.
    hudLoaded_ = false;
    menuLoaded_ = false;
    state_ = GameState::Menu;
    menuOpen_ = true;
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        // Default: only main menu visible; hide HUD / full_version / subpanels
        bool isMenu = (p.sceneName == "menu_ui");
        bool isHud = (p.sceneName == "hud_ui");
        bool isFull = (p.sceneName.find("full_version") != std::string::npos);
        p.visible = isMenu;
        p.doc.SetAllVisible(isMenu);
        if (isHud) hudLoaded_ = true;
        if (isMenu) {
            menuLoaded_ = true;
            // Same screen position as Select Terrain — must stay hidden (Visible=0 in menu.txt)
            if (UIElement* fv = p.doc.Find("menu_full_version")) {
                fv->visible = false;
                fv->hitTest = false;
            }
        }
        if (isFull) {
            p.visible = false;
            p.doc.SetAllVisible(false);
        }
    }
    SetPanelVisiblePattern("full_version_*", false);
    SetPanelVisiblePattern("hud_*", false);
    SetPanelVisiblePattern("select_terrain_*", false);
    SetPanelVisiblePattern("new_terrain_*", false);
    SetPanelVisiblePattern("options_*", false);
    SetPanelVisiblePattern("menu_*", true);
    // SetPanelVisiblePattern(menu) re-applies SetAllVisible — hide full version again
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (UIElement* fv = p.doc.Find("menu_full_version")) {
            fv->visible = false;
            fv->hitTest = false;
        }
    }

    if (!hudLoaded_)
        hudLoaded_ = hud_.LoadAsset("ui/hud.txt");
    if (!menuLoaded_) {
        menuLoaded_ = menu_.LoadAsset("ui/menu.txt");
        if (menuLoaded_) menu_.SetAllVisible(true);
    }
    fonts_.FindOrLoad("Sans", 16);
    fonts_.FindOrLoad("Sans", 18);
    fonts_.FindOrLoad("Sans", 20);
    fonts_.FindOrLoad("Sans", 22);
    fonts_.FindOrLoad("Sans", 24);
    fonts_.FindOrLoad("Sans", 28);
    menuOpen_ = true;
    state_ = GameState::Menu;

    // Cold start: title start_ui (Select Terrain | New Terrain). Modal until Play.
    forceWorldSelect_ = true;
    ShowStartScreen();
    EnsureStartupWorldSelectUI();
    GAME_LOGI("InitUI: start_ui (slot hint=%d, saves=%d)",
              activeSaveSlot_, ScanSaveSlots());
}

// ---------------------------------------------------------------------------
// UISceneObject panels + ElementClickedMessage (from start.scene)
// Original: each UISceneObject has FileName + ElementClickedMessage[] strings.
// "menu_* SetVisible 1" matches scene object names (menu_ui), not only element
// name prefixes. Element clicks match the first token of each message.
// ---------------------------------------------------------------------------

static std::string NormalizeUIAssetPath(const std::string& fileName) {
    // start.scene uses "Screen/ui/hud.txt"; assets live under "ui/hud.txt"
    std::string p = fileName;
    if (p.size() >= 7 && (p.compare(0, 7, "Screen/") == 0 || p.compare(0, 7, "screen/") == 0))
        p = p.substr(7);
    // also accept leading slash
    while (!p.empty() && p[0] == '/') p.erase(p.begin());
    return p;
}

void Game::LoadUIPanelsFromScene() {
    // Dynamic: walk Scene::objects for UISceneObject entries produced by
    // Scene::Load("scenes/start.scene"). No hard-coded panel list.
    uiPanels_.clear();
    for (SceneObject* obj : scene_.objects) {
        if (!obj || obj->GetKind() != SceneObject::Kind::UI) continue;
        auto* ui = static_cast<UISceneObject*>(obj);
        if (ui->fileName.empty()) continue;

        UIPanel panel;
        panel.sceneName = ui->name.empty() ? ui->fileName : ui->name;
        std::string asset = NormalizeUIAssetPath(ui->fileName);
        panel.loaded = panel.doc.LoadAsset(asset.c_str());
        panel.visible = false;
        panel.clickMsgs = ui->elementClickedMessages;
        panel.dragMsgs = ui->elementDraggedMessages;
        if (!panel.loaded) {
            std::cout << "UI panel load FAILED: sceneName=" << panel.sceneName
                      << " asset=" << asset << std::endl;
        } else {
            std::cout << "UI panel loaded: " << panel.sceneName
                      << " <- " << asset
                      << " msgs=" << panel.clickMsgs.size() << std::endl;
        }
        uiPanels_.push_back(std::move(panel));
    }
    if (uiPanels_.empty()) {
        std::cout << "LoadUIPanelsFromScene: no UISceneObjects in scene "
                  << "(start.scene parse missing FileName/messages?)" << std::endl;
    }
}


void Game::ApplyUIMetrics() {
    int w = screenW_ > 0 ? screenW_ : 800;
    int h = screenH_ > 0 ? screenH_ : 480;
    uiMetrics_.Init(w, h, screenSizeEnum_);
    // ApplyMetrics is not idempotent → reload design assets, but MUST preserve
    // which panel was on screen. OnCreateGLContext calls this after every
    // resume; previously all panels came back with visible=false → blank UI
    // (text/HUD gone until user opened a menu and forced visibility again).
    std::map<std::string, bool> wasVisible;
    for (const auto& p : uiPanels_)
        wasVisible[p.sceneName] = p.visible;

    if (!uiPanels_.empty()) {
        LoadUIPanelsFromScene();
        for (auto& p : uiPanels_) {
            if (!p.loaded) continue;
            p.doc.ApplyMetrics(uiMetrics_);
            p.doc.SetGridData(&grid_);
            p.doc.ResolveAll((float)w, (float)h);
            if (p.sceneName == "hud_ui")
                hudLoaded_ = true;
            else if (p.sceneName == "menu_ui")
                menuLoaded_ = true;
            auto it = wasVisible.find(p.sceneName);
            if (it != wasVisible.end() && it->second) {
                p.visible = true;
                p.doc.SetAllVisible(true);
            }
        }
    }
    // If reload wiped everything (first metrics pass / unknown names), restore
    // a sane screen from game state rather than leaving a blank framebuffer.
    RestoreUIAfterContextRecreate();
    std::cout << "GameUIMetrics: enum=" << (int)screenSizeEnum_
              << " physical=" << w << "x" << h
              << " logicalW=" << uiMetrics_.logicalW
              << " button=" << uiMetrics_.buttonSize
              << " font=" << uiMetrics_.fontSize << std::endl;
}

void Game::RestoreUIAfterContextRecreate() {
    // Called after EGL context rebuild / UI panel reload.
    bool anyVisible = false;
    for (const auto& p : uiPanels_) {
        if (p.visible && p.loaded) {
            anyVisible = true;
            break;
        }
    }
    if (anyVisible) {
        SyncMenuOpenFromPanels();
        return;
    }

    if (state_ == GameState::Playing) {
        if (menuOpen_) {
            // In-game pause / options — put main menu chrome back
            OpenMenu();
        } else {
            SetPanelVisiblePattern("hud_*", true);
            SetPanelVisiblePattern("menu_*", false);
            SetPanelVisiblePattern("select_terrain_*", false);
            SetPanelVisiblePattern("options_*", false);
            menuOpen_ = false;
            input_.SetMenuMode(false);
        }
    } else {
        // Title screen
        forceWorldSelect_ = true;
        ShowStartScreen();
        EnsureStartupWorldSelectUI();
    }
}

void Game::SelectScreenSize(ScreenSizeEnum e) {
    // Game::SelectScreenSize @ 0x63ef0 → pending + ReloadUI
    pendingScreenSize_ = (int)e;
    screenSizeEnum_ = e;
    LoadUIPanelsFromScene();
    ApplyUIMetrics();
    for (auto& p : uiPanels_) {
        if (p.sceneName == "hud_ui" && p.loaded)
            hudLoaded_ = true;
        else if (p.sceneName == "menu_ui" && p.loaded)
            menuLoaded_ = true;
    }
    RefreshDynamicUILabels();
}

bool Game::MatchNamePattern(const std::string& name, const std::string& pattern) const {
    // Wildcard: "frame*" matches "frame", "frame_background"; "menu_*" matches "menu_ui"
    if (pattern.empty()) return false;
    if (pattern.back() == '*') {
        std::string prefix = pattern.substr(0, pattern.size() - 1);
        return name.size() >= prefix.size() &&
               name.compare(0, prefix.size(), prefix) == 0;
    }
    return name == pattern;
}

void Game::SetPanelVisiblePattern(const std::string& pattern, bool visible) {
    // HUD is allowed in Menu state as a recovery path (hud_menu → OpenMenu /
    // EnterGameList). Do not gate hud_* visibility on GameState.
    for (auto& p : uiPanels_) {
        if (MatchNamePattern(p.sceneName, pattern)) {
            p.visible = visible;
            // Element visibility so Draw skips hidden trees
            p.doc.SetAllVisible(visible);
            // menu_full_version sits on the same rect as menu_select_terrain
            // (Visible=0 in menu.txt). SetAllVisible(true) re-shows it — force off.
            if (visible && p.sceneName.find("menu") != std::string::npos) {
                if (UIElement* fv = p.doc.Find("menu_full_version")) {
                    fv->visible = false;
                    fv->hitTest = false;
                }
            }
        }
    }
    // Full-version *panel* (full_version_ui) stays hidden unless user opens it
    if (visible && (pattern.find("menu") != std::string::npos)) {
        for (auto& p : uiPanels_) {
            if (!p.loaded) continue;
            if (p.sceneName.find("full_version") != std::string::npos) {
                p.visible = false;
                p.doc.SetAllVisible(false);
            }
        }
    }
    // Binary Enter*Settings / open panel paths call Update* to fill *_v labels
    // immediately (not only after first drag).
    if (visible) {
        if (MatchNamePattern("controls_options_ui", pattern) || pattern == "controls_options_*")
            EnterControlsSettings(); // SetValue from applied sensitivity, then label
        if (MatchNamePattern("game_options_ui", pattern) || pattern == "game_options_*")
            // Binary EnterGameSettings @ 0x66e20: SetValue(time) from world index,
            // then UpdateTimeOfDay for label only — must NOT write clock from stale
            // slider CurrentValue on open.
            EnterGameSettings();
        if (MatchNamePattern("terrain_options_ui", pattern) || pattern == "terrain_options_*"
            || MatchNamePattern("new_terrain_ui", pattern) || pattern == "new_terrain_*") {
            // SetAllVisible(true) above re-showed every element; re-apply
            // generator-dependent visibility (SelectTerrainType @ 0x65de0).
            SelectTerrainType(terrainType_);
            // Ensure slider thumbs + integer labels match CurrentValue after show.
            for (auto& p : uiPanels_) {
                if (!p.loaded || !p.visible) continue;
                if (p.sceneName.find("terrain_options") == std::string::npos
                    && p.sceneName.find("new_terrain") == std::string::npos)
                    continue;
                p.doc.LayoutSliders();
            }
            // Leaving play → new terrain menu: one thumb of the current world
            if (state_ == GameState::Playing)
                RequestScreenshotCapture();
        }
        if (MatchNamePattern("select_terrain_ui", pattern) || pattern == "select_terrain_*") {
            if (state_ == GameState::Playing)
                RequestScreenshotCapture();
        }
    }
    // Legacy fallback members if panels not used
    if (!uiPanels_.empty()) {
        SyncMenuOpenFromPanels();
        return;
    }
    if (MatchNamePattern("hud_ui", pattern) || pattern == "hud_*") {
        if (hudLoaded_) hud_.SetAllVisible(visible);
    }
    if (MatchNamePattern("menu_ui", pattern) || pattern == "menu_*") {
        if (menuLoaded_) menu_.SetAllVisible(visible);
    }
    SyncMenuOpenFromPanels();
}

void Game::SyncMenuOpenFromPanels() {
    // menuOpen_ when any non-hud panel is visible (blocks look/movement)
    bool any = false;
    for (const auto& p : uiPanels_) {
        if (!p.visible) continue;
        if (p.sceneName == "hud_ui") continue;
        any = true;
        break;
    }
    menuOpen_ = any;
    input_.SetMenuMode(any);
}

void Game::RunElementClickedMessage(const std::string& fullMsg) {
    // "elemPattern;cmd;cmd;..." — skip first token (already matched), run the rest
    size_t start = fullMsg.find(';');
    if (start == std::string::npos) return;
    std::string rest = fullMsg.substr(start + 1);
    size_t pos = 0;
    while (pos < rest.size()) {
        size_t semi = rest.find(';', pos);
        std::string cmd = (semi == std::string::npos) ? rest.substr(pos) : rest.substr(pos, semi - pos);
        // trim
        while (!cmd.empty() && (cmd.front() == ' ' || cmd.front() == '\t')) cmd.erase(cmd.begin());
        while (!cmd.empty() && (cmd.back() == ' ' || cmd.back() == '\t')) cmd.pop_back();
        if (!cmd.empty()) ParseAndRunCommand(cmd);
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
}

Game::UIPanel* Game::FindVisiblePanelHit(float x, float y, UIElement** outHit) {
    *outHit = nullptr;
    // Prefer non-hud panels (they draw on top); then hud
    for (auto& p : uiPanels_) {
        if (!p.visible || !p.loaded) continue;
        if (p.sceneName == "hud_ui") continue;
        p.doc.ResolveAll((float)screenW_, (float)screenH_);
        UIElement* hit = p.doc.HitTest(x, y);
        if (hit) {
            *outHit = hit;
            return &p;
        }
    }
    for (auto& p : uiPanels_) {
        if (!p.visible || !p.loaded) continue;
        if (p.sceneName != "hud_ui") continue;
        p.doc.ResolveAll((float)screenW_, (float)screenH_);
        UIElement* hit = p.doc.HitTest(x, y);
        if (hit) {
            *outHit = hit;
            return &p;
        }
    }
    return nullptr;
}

void Game::OpenMenu() {
    RequestScreenshotCapture(); // capture 3D before UI covers it
    // Block edits stay in RAM until SaveColumn/SaveWorld. SetView only flushes
    // columns that leave the window — quit without moving lost all builds.
    if (state_ == GameState::Playing && activeSaveSlot_ >= 0 &&
        activeSaveSlot_ < kNumSaveSlots) {
        SaveWorld(activeSaveSlot_);
    }
    // Leaving new_terrain without Create must not leave UI terrainType_ as the
    // draft generator — stream/header identity stay on the open world.
    if (state_ == GameState::Playing)
        RestoreActiveWorldUiIdentity();

    // start.scene hud_menu message: hud_* SetVisible 0; menu_* SetVisible 1
    SetPanelVisiblePattern("hud_*", false);
    SetPanelVisiblePattern("start_*", false);
    SetPanelVisiblePattern("menu_*", true);
    SetPanelVisiblePattern("new_terrain_*", false);
    SetPanelVisiblePattern("full_version_*", false);
    SetPanelVisiblePattern("select_terrain_*", false);
    SetPanelVisiblePattern("terrain_info_*", false);
    SetPanelVisiblePattern("options_*", false);
    SetPanelVisiblePattern("controls_options_*", false);
    SetPanelVisiblePattern("graphics_options_*", false);
    SetPanelVisiblePattern("game_options_*", false);
    menuOpen_ = true;
}

void Game::CloseMenu() {
    // Not in a world: back to title start_ui (never void / block palette).
    if (state_ != GameState::Playing) {
        forceWorldSelect_ = true;
        ShowStartScreen();
        return;
    }
    RestoreActiveWorldUiIdentity();
    SetPanelVisiblePattern("hud_*", true);
    SetPanelVisiblePattern("menu_*", false);
    SetPanelVisiblePattern("new_terrain_*", false);
    SetPanelVisiblePattern("full_version_*", false);
    SetPanelVisiblePattern("select_terrain_*", false);
    SetPanelVisiblePattern("options_*", false);
    SetPanelVisiblePattern("controls_options_*", false);
    SetPanelVisiblePattern("graphics_options_*", false);
    SetPanelVisiblePattern("game_options_*", false);
    SetPanelVisiblePattern("terrain_info_*", false);
    SetPanelVisiblePattern("delete_terrain_*", false);
    SetPanelVisiblePattern("message_frame_*", false);
    SetPanelVisiblePattern("terrain_options_*", false);
    menuOpen_ = false;
}


void Game::HandleTouchMove(int x, int y) {
    float fx = (float)x, fy = (float)y;
    for (auto& p : uiPanels_) {
        if (!p.visible || !p.loaded) continue;
        for (auto& e : p.doc.All()) {
            if (!e.isDragging) continue;
            // Binary UpdateDragAction: slider thumb or free-drag clamped to parent
            p.doc.UpdateDragAction(&e, fx, fy);
            // Slider value bindings — update companion *_v labels
            UIElement* slider = (e.type == UIElement::Type::Slider) ? &e
                : (e.parent && e.parent->type == UIElement::Type::Slider) ? e.parent : nullptr;
            if (slider && slider->type == UIElement::Type::Slider) {
                // Binary: ElementDraggedMessage → Game Call UpdateSensitivity / UpdateTimeOfDay /
                // UpdateTerrainSize / UpdateTestFlyingBlocks / UpdateTestGroundLevel.
                // Those functions format *_v labels (not raw currentValue).
                for (const auto& msg : p.dragMsgs) {
                    size_t semi = msg.find(';');
                    std::string pat = (semi == std::string::npos) ? msg : msg.substr(0, semi);
                    if (MatchNamePattern(slider->name, pat)
                        || (slider->name.size() > 2
                            && MatchNamePattern(slider->name.substr(0, slider->name.size() - 2) + "_i", pat))
                        || MatchNamePattern(e.name, pat)) {
                        if (semi != std::string::npos)
                            RunElementClickedMessage(msg);
                        break;
                    }
                }
                // Fallback if scene has no ElementDraggedMessage for this slider:
                if (slider->name == "sensitivity" || slider->name == "sensitivity_i")
                    UpdateSensitivity();
                else if (slider->name == "time" || slider->name == "time_i"
                         || slider->name == "time_of_day") {
                    // Player is dragging → commit clock (binary Apply does this
                    // on confirm; live drag mirrors sky immediately).
                    timeSliderApplyClock_ = true;
                    UpdateTimeOfDay();
                    timeSliderApplyClock_ = false;
                }
                else if (slider->name == "terrain_size" || slider->name == "terrain_size_i"
                         || slider->name == "test_terrain_size" || slider->name == "test_terrain_size_i")
                    UpdateTerrainSize();
                else if (slider->name == "test_flying_blocks" || slider->name == "test_flying_blocks_i")
                    UpdateTestFlyingBlocks();
                else if (slider->name == "test_ground_level" || slider->name == "test_ground_level_i"
                         || slider->name == "flat_ground_level" || slider->name == "flat_ground_level_i")
                    UpdateTestGroundLevel();
            }
            return;
        }
    }
}

void Game::FireElementClicked(UIPanel* panel, const std::string& elementName) {
    if (!panel || elementName.empty()) return;

    // Select Terrain prev/next — handle by name first so flipping works even if
    // DSL pattern match fails or play overlaps hit-tests.
    if (panel->sceneName.find("select_terrain") != std::string::npos) {
        if (elementName == "prev" || elementName == "Prev") {
            SelectPrev();
            GAME_LOGI("SelectTerrain prev → index=%d/%d", gameListIndex_,
                      (int)gameList_.size());
            return;
        }
        if (elementName == "next" || elementName == "Next") {
            SelectNext();
            GAME_LOGI("SelectTerrain next → index=%d/%d", gameListIndex_,
                      (int)gameList_.size());
            return;
        }
        if (elementName == "play" || elementName == "Play") {
            // Same as "Game Play" DSL
            int slot = 0;
            if (!gameList_.empty() && gameListIndex_ >= 0 &&
                gameListIndex_ < (int)gameList_.size())
                slot = gameList_[(size_t)gameListIndex_].slot;
            forceWorldSelect_ = false;
            Play(slot);
            if (state_ == GameState::Playing) {
                SetPanelVisiblePattern("select_terrain_*", false);
                SetPanelVisiblePattern("terrain_info_*", false);
                SetPanelVisiblePattern("menu_*", false);
                SetPanelVisiblePattern("hud_*", true);
                menuOpen_ = false;
            }
            return;
        }
    }

    for (const auto& msg : panel->clickMsgs) {
        size_t semi = msg.find(';');
        std::string pat = (semi == std::string::npos) ? msg : msg.substr(0, semi);
        if (MatchNamePattern(elementName, pat)) {
            RunElementClickedMessage(msg);
            return;
        }
    }
}

void Game::HandleTouchRelease(int x, int y) {
    float fx = (float)x, fy = (float)y;
    const bool wasDragging = touchWasDragging_;
    touchWasDragging_ = false;

    // Clear pressed / drag flags on all elements (binary: clear 0x4000, set 0x10000)
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        for (auto& e : p.doc.All()) {
            if (e.isDragging) e.isDragging = false;
            if (e.pressed || (e.touchState & UIElement::kTouchPressed)) {
                e.pressed = false;
                e.touchState &= ~UIElement::kTouchPressed;
                e.touchState |= UIElement::kTouchReleased;
            }
            for (auto* c : e.children) {
                if (!c) continue;
                if (c->isDragging) c->isDragging = false;
                if (c->pressed) {
                    c->pressed = false;
                    c->touchState &= ~UIElement::kTouchPressed;
                    c->touchState |= UIElement::kTouchReleased;
                }
            }
        }
    }

    // Slider drag: no ElementClickedMessage (binary CheckElementState skips while dragging)
    if (wasDragging) {
        pressedPanel_ = nullptr;
        pressedElementName_.clear();
        return;
    }

    // Click = press + release (0x8000). Prefer release hit if still on same control;
    // else use the element that was pressed (release can drift slightly).
    UIElement* releaseHit = nullptr;
    UIPanel* releasePanel = FindVisiblePanelHit(fx, fy, &releaseHit);
    std::string clickName;
    UIPanel* clickPanel = nullptr;
    if (releaseHit && releasePanel && pressedPanel_ == releasePanel
        && !pressedElementName_.empty()
        && (releaseHit->name == pressedElementName_
            || MatchNamePattern(releaseHit->name, pressedElementName_))) {
        clickName = releaseHit->name;
        clickPanel = releasePanel;
        releaseHit->touchState |= UIElement::kTouchClicked;
    } else if (pressedPanel_ && !pressedElementName_.empty()) {
        // Released outside original control → still fire if release is over same panel
        // and name was a button (binary keeps click if press+release on same element).
        // Strict: only if releaseHit is null OR still same name.
        if (!releaseHit || releaseHit->name == pressedElementName_) {
            clickName = pressedElementName_;
            clickPanel = pressedPanel_;
            if (releaseHit) releaseHit->touchState |= UIElement::kTouchClicked;
        }
    }

    pressedPanel_ = nullptr;
    pressedElementName_.clear();

    if (clickPanel && !clickName.empty())
        FireElementClicked(clickPanel, clickName);
}


void Game::HandleTouchPress(int x, int y) {
    // Binary: UpdateTouchState sets pressed (0x4000) only. Click (0x8000) +
    // ElementClickedMessage fire on release via CheckElementState.
    float fx = (float)x, fy = (float)y;
    UIElement* hit = nullptr;
    UIPanel* panel = FindVisiblePanelHit(fx, fy, &hit);

    pressedPanel_ = nullptr;
    pressedElementName_.clear();
    touchWasDragging_ = false;

    // Miss on open menu → frame* close (same as clicking background frame).
    // Modal world list: ignore empty-space / frame dismiss until Play.
    if (!panel || !hit) {
        if (menuOpen_) {
            if (forceWorldSelect_ && state_ != GameState::Playing)
                return;
            for (auto& p : uiPanels_) {
                if (!p.visible || p.sceneName == "hud_ui") continue;
                for (const auto& msg : p.clickMsgs) {
                    if (msg.compare(0, 6, "frame*") == 0) {
                        RunElementClickedMessage(msg);
                        return;
                    }
                }
            }
            CloseMenu();
        }
        return;
    }

    // Binary UpdateTouchState: set pressed (0x4000) on hit element
    hit->pressed = true;
    hit->touchState |= UIElement::kTouchPressed;
    hit->touchState &= ~(UIElement::kTouchClicked | UIElement::kTouchReleased);

    // Slider: trough or Draggable thumb → drag path, no click on release
    {
        UIElement* slider = nullptr;
        UIElement* thumb = nullptr;
        if (hit->type == UIElement::Type::Slider) {
            slider = hit;
            if (!hit->children.empty()) thumb = hit->children[0];
        } else if (hit->draggable) {
            slider = panel->doc.FindSliderForThumb(hit);
            thumb = hit;
        }
        if (slider && slider->type == UIElement::Type::Slider) {
            touchWasDragging_ = true;
            slider->isDragging = true;
            slider->pressed = true;
            slider->touchState |= UIElement::kTouchPressed;
            if (thumb) {
                thumb->isDragging = true;
                thumb->pressed = true;
                thumb->touchState |= UIElement::kTouchPressed;
            }
            panel->doc.UpdateDragAction(thumb ? thumb : slider, (float)x, (float)y);
            HandleTouchMove(x, y);
            return;
        }
    }

    // Remember for release-click; do NOT dispatch messages here
    pressedPanel_ = panel;
    pressedElementName_ = hit->name;
}


void Game::ApplySceneConfigs() {
    // EntityPlayerSet → player set. Do NOT write InputMgr sensitivity here:
    // start.scene TouchSensitivity (~0.33) used to overwrite EXPG after
    // LoadGameSettingsFile → slider "1" never matched actual look scale.
    if (scene_.playerSet.present) {
        playerSet_.SetConfig(scene_.playerSet);
    }
    // Camera projection (pose still follows player each frame)
    if (scene_.camera.present) {
        const SceneCameraConfig& cc = scene_.camera;
        camera_.SetPerspective(cc.fieldOfView, 1.777f, cc.nearPlane);
        camera_.SetFarPlane(cc.farPlane);
        camera_.SetViewportRect(cc.viewportX0, cc.viewportY0,
                                cc.viewportX1 - cc.viewportX0,
                                cc.viewportY1 - cc.viewportY0);
    }
    // GridModel → materials path, fluid flow speeds (LoadTextures paths applied in GLApplication)
    if (scene_.gridModel.present) {
        const SceneGridModelConfig& gm = scene_.gridModel;
        fluidAnim.SetFlowSpeeds(gm.waterFlowSpeed, gm.lavaFlowSpeed);
        // MtlDescFileName → GridData::LoadMaterials (binary GridModel owns this path)
        if (!gm.mtlDescFileName.empty()) {
            grid_.LoadMaterials(gm.mtlDescFileName.c_str());
        }
        // Plane colors stored for render path; full underwater plane mesh not yet restored
        waterPlaneR_ = gm.waterPlaneR; waterPlaneG_ = gm.waterPlaneG;
        waterPlaneB_ = gm.waterPlaneB; waterPlaneA_ = gm.waterPlaneA;
        lavaPlaneR_ = gm.lavaPlaneR; lavaPlaneG_ = gm.lavaPlaneG;
        lavaPlaneB_ = gm.lavaPlaneB; lavaPlaneA_ = gm.lavaPlaneA;
        useProceduralTextures_ = gm.useProceduralTextures;
    }
    timeMultiplier_ = scene_.globals.timeMultiplier;
    if (timeMultiplier_ < 0.01f) timeMultiplier_ = 0.01f;
    // Globals.MaxTimestep (ms). Binary Scene::Update: if elapsed > MaxTimestep &&
    // MaxTimestep != 0 → elapsed = MaxTimestep. 0 disables the clamp.
    maxTimestepMs_ = scene_.globals.maxTimestep;
    if (maxTimestepMs_ < 0) maxTimestepMs_ = 0;
}

void Game::InitSceneConnections() {
    // Original @ 0x66800 size 596 — connects UI message handlers to Game methods
}

void Game::Play(int slot, bool forceNew) {
    // Original @ 0x6c720 — load/create world, spawn player
    // Persist the world we are leaving (blocks + pose) before swapping slots.
    // Use the slot we are LEAVING (activeSaveSlot_ before it is overwritten).
    if (state_ == GameState::Playing && activeSaveSlot_ >= 0 &&
        activeSaveSlot_ < kNumSaveSlots && activeSaveSlot_ != slot) {
        SaveWorld(activeSaveSlot_);
    }
    forceNewWorld_ = forceNew;
    // Flush previous world's thumbnail to disk before switching slots.
    // MUST clear the RAM buffer afterward — otherwise UpdateGameListUI falls
    // back to the previous world's pixels under the NEW slot (screenshotSlot_
    // was already reassigned) and shows a stolen preview for worlds with no DDS.
    if (screenshot_.width > 0 && !screenshot_.pixels.empty()) {
        int prev = screenshotSlot_;
        if (prev < 0 || prev >= kNumSaveSlots) prev = activeSaveSlot_;
        if (prev >= 0 && prev < kNumSaveSlots && prev != slot) {
            screenshotSlot_ = prev;
            SaveScreenshot();
        }
        screenshot_.Clear();
    }
    screenshotPending_ = false;
    screenshotValid_ = false;
    createScreenshotFrames_ = -1;
    state_ = GameState::Loading;
    activeSaveSlot_ = slot;
    screenshotSlot_ = slot;
    ++worldEpoch_; // signal GLApplication to drop meshes + reupload textures
    forceWorldSelect_ = false; // selecting a world ends the modal list

    // Draw-distance → resident window size (binary kGridDataSizes)
    int level = (int)drawDistancePending_;
    if (level < 0) level = 0;
    if (level > 3) level = 3;
    drawDistance_ = (DrawDistance)level;
    const int resX = s_DrawDistanceSize[level][0];
    const int resY = s_DrawDistanceSize[level][1];
    const int resZ = s_DrawDistanceSize[level][2];
    int vd = (resX - 0x20) / 2;
    if (vd < 16) vd = 16;
    grid_.SetViewDistanceCells(vd);

    // Try load existing EXP1 save first — unless Create forced a brand-new world.
    char savePath[512];
    GetSaveName(savePath, "save%02d.dat", slot);
    FILE* probe = forceNewWorld_ ? nullptr : std::fopen(savePath, "rb");
    if (probe) {
        std::fclose(probe);
        // Restore EXPS header (pose, terrain, seed, time) before SpawnPlayer
        header_ = GameHeader();
        headerLoaded_ = false;
        {
            int fsz = 0;
            if (LoadGameHeaderFromSaveFile(savePath, header_, &fsz) &&
                header_.magic == GameHeader::kMagic) {
                headerLoaded_ = true;
                int tt = header_.terrainType;
                if (tt < 0 || tt >= (int)TerrainType::Count) tt = (int)TerrainType::Earth;
                SelectTerrainType((TerrainType)tt);
                // EXPS groundLevel / flyingBlocks drive on-demand column gen.
                // Without this, stream seams use UI defaults (0.5) → empty/mismatch
                // chunks next to original columns; type can also "drift" on re-save.
                flatGroundLevel_ = header_.groundLevel;
                testGroundLevel_ = header_.groundLevel;
                testFlyingBlocks_ = header_.flyingBlocks;
                if (flatGroundLevel_ < 0.f) flatGroundLevel_ = 0.f;
                if (flatGroundLevel_ > 1.f) flatGroundLevel_ = 1.f;
                if (testGroundLevel_ < 0.f) testGroundLevel_ = 0.f;
                if (testGroundLevel_ > 1.f) testGroundLevel_ = 1.f;
                if (testFlyingBlocks_ < 0.f) testFlyingBlocks_ = 0.f;
                if (testFlyingBlocks_ > 1.f) testFlyingBlocks_ = 1.f;
                if (header_.timeOfDay > 0)
                    worldTimeMs_ = header_.timeOfDay;
            }
        }
        grid_.AllocateResident(resX, resY, resZ, 0, 0, 0);  // size hint before LoadWorld
        if (grid_.LoadWorld(savePath)) {
            if (worldTimeMs_ <= 0)
                worldTimeMs_ = 8LL * 50304LL;
            timeOfDay_ = (float)worldTimeMs_ / 1209600.f;
            // Re-init generators for on-demand columns still missing from EXP1
            {
                int64_t seed = 0;
                int tidx = terrainSizeIndex_;
                if (tidx < 0) tidx = 0;
                // Prefer EXPS seed always when header present (0 is valid)
                if (headerLoaded_)
                    seed = (int64_t)header_.seed;
                else
                    seed = (int64_t)slot * 0x1234ABCDLL + (int64_t)tidx * 0x9E3779B1LL;
                worldSeed_ = seed;
                genTest_.Init(grid_, seed, testGroundLevel_, testFlyingBlocks_);
                genFlat_.Init(grid_, seed, flatGroundLevel_);
                genEarth_.Init(grid_, seed);
                genShore_.Init(grid_, seed);
                grid_.SetStreamGenerator(&Game::StreamGenThunk, this);
                StampActiveWorldIdentity();
                // LoadWorld only LoadColumn — misses become permanent air holes
                // because SetView only fills on window shift. Generate voids now.
                grid_.FillMissingResidentColumns(true);
            }
            // Loaded columns may have region.dirty cleared by InitRegions/AllocateResident
            // order — mark resident so meshes rebuild (esp. after GL context loss).
            {
                int rxCount = (grid_.sizeX + 15) / 16;
                int rzCount = (grid_.sizeZ + 15) / 16;
                for (int rz = 0; rz < rzCount; ++rz)
                    for (int rx = 0; rx < rxCount; ++rx)
                        grid_.MarkColumnAndNeighborsDirty(grid_.originX + rx * 16,
                                                          grid_.originZ + rz * 16);
            }
            SpawnPlayer();
            if (headerLoaded_ && (header_.flags & 1))
                SetFlying(true);
            // Always re-center resident window on spawn pose (streaming or not).
            // Without this, a previous world's origin can leave the player over
            // unloaded/empty columns until the first SetView shift.
            if (player_) {
                Vector pp = player_->GetPosition();
                Vector look = player_->GetLookDirection();
                if (grid_.IsStreamingWorld()) {
                    grid_.SetView(pp.x, pp.z, look.x, look.z);
                    while (grid_.HasPendingStreaming())
                        grid_.ProcessStreaming(1, look.x, look.z);
                    grid_.FillMissingResidentColumns(true);
                    grid_.ProcessColumnVisibility(look.x, look.z);
                }
            }
            state_ = GameState::Playing;
            UpdateAndSaveGameSettings(GameState::Playing);
            menuOpen_ = false;
            // No background capture on load — only Create / menu / app pause.
            for (auto& p : uiPanels_) {
                if (!p.loaded) continue;
                if (p.sceneName == "hud_ui") {
                    p.visible = true;
                    p.doc.SetAllVisible(true);
                    hudLoaded_ = true;
                } else {
                    p.visible = false;
                    p.doc.SetAllVisible(false);
                }
            }
            return;
        }
    }

    // —— New world ——
    // Resident window (draw-distance) is generated immediately so the player
    // never spawns in a void. Logical size comes from the terrain_size slider.
    // Columns outside the window are generated on demand when SetView streams
    // them in (kiloblocks FillRegions: LoadChunk miss → generator → SaveChunk).
    header_ = GameHeader();
    headerLoaded_ = false; // SpawnPlayer uses generator start, not a stale pose
    header_.magic = 0;
    header_.position[0] = header_.position[1] = header_.position[2] = 0.f;
    header_.xRotation = header_.yRotation = 0.f;
    header_.flags = 0;
    // Drop previous world's open EXP1 handle so we never write columns into it.
    grid_.CloseStorage();
    // New world never inherits fly mode from the previous session.
    SetFlying(false);

    // Pull latest More… slider values BEFORE reading size / Init generators.
    // Update* used to only refresh labels — members stayed at defaults.
    UpdateTerrainSize();
    UpdateTestGroundLevel();
    UpdateTestFlyingBlocks();

    const int (*table)[3] = ActiveWorldSizeTable();
    int tidx = terrainSizeIndex_;
    if (tidx < 0) tidx = 0;
    if (tidx >= kWorldSizeCount) tidx = kWorldSizeCount - 1;
    int worldXZ = table[tidx][0];
    int worldY = table[tidx][1];
    if (worldY < 64) worldY = 128;
    int half = worldXZ / 2;
    // Block space is Y in [0, worldY) — same as binary GridData / kiloblocks.
    // Scene WorldSizeMin.y=-64 / Max.y=sizeY+64 is entity clamp only, not origin.
    int ymin = 0;
    int ymax = worldY;
    grid_.SetLogicalWorldBounds(-half, ymin, -half, half, ymax, half);

    // min(DD, world) + origin pin via single helper (kiloblocks model).
    int winX = 0, winZ = 0, ox = 0, oz = 0;
    grid_.PlaceResidentWindow(resX, resZ, 0.f, 0.f, winX, winZ, ox, oz);
    grid_.AllocateResident(winX, worldY, winZ, ox, ymin, oz);
    // Keep worldMin/Max as logical for terrain height sampling
    grid_.worldMin = Vector((float)(-half), (float)ymin, (float)(-half));
    grid_.worldMax = Vector((float)half, (float)ymax, (float)half);
    // Stream only when the logical world does not fit in the resident window.
    if (worldXZ > winX || worldXZ > winZ)
        grid_.SetStreamingWorld(true);
    else
        grid_.SetStreamingWorld(false);

    GAME_LOGI("Play NEW slot=%d logicalXZ=%d Y=%d window=%dx%dx%d@(%d,%d) stream=%d valid=%d path=%s",
              slot, worldXZ, worldY, winX, worldY, winZ, ox, oz,
              grid_.IsStreamingWorld() ? 1 : 0,
              grid_.IsResidentWindowValid() ? 1 : 0, savePath);

    int64_t seed = (int64_t)slot * 0x1234ABCDLL + (int64_t)tidx * 0x9E3779B1LL;
    worldSeed_ = seed;
    // Stamp EXPS fields so first UpdateAndSaveGameHeader matches generator Init
    header_.terrainType = (int)terrainType_;
    header_.seed = (uint64_t)seed;
    header_.groundLevel = (terrainType_ == TerrainType::Flat) ? flatGroundLevel_
                        : (terrainType_ == TerrainType::Test) ? testGroundLevel_ : 0.5f;
    if (header_.groundLevel < 0.f) header_.groundLevel = 0.f;
    if (header_.groundLevel > 1.f) header_.groundLevel = 1.f;
    header_.flyingBlocks = (terrainType_ == TerrainType::Test) ? testFlyingBlocks_ : 0.f;
    if (header_.flyingBlocks < 0.f) header_.flyingBlocks = 0.f;
    if (header_.flyingBlocks > 1.f) header_.flyingBlocks = 1.f;
    genTest_.Init(grid_, seed, testGroundLevel_, testFlyingBlocks_);
    genFlat_.Init(grid_, seed, flatGroundLevel_);
    genEarth_.Init(grid_, seed);
    genShore_.Init(grid_, seed);
    // On-demand columns for the rest of the logical world
    grid_.SetStreamGenerator(&Game::StreamGenThunk, this);
    StampActiveWorldIdentity();
    grid_.SetBatchFlag(1);
    if (terrainType_ == TerrainType::Flat) {
        genFlat_.Generate(grid_, ox, oz, ox + resX, oz + resZ);
    } else if (terrainType_ == TerrainType::Test) {
        genTest_.Generate(grid_, ox, oz, ox + resX, oz + resZ);
    } else if (terrainType_ == TerrainType::Shore) {
        genShore_.Generate(grid_, ox, oz, ox + resX, oz + resZ);
    } else {
        genEarth_.Generate(grid_, ox, oz, ox + resX, oz + resZ);
    }
    grid_.SetBatchFlag(0);
    grid_.SyncHierarchyFromStates();
    // Worldgen liquid states may lack 0x4000; mark all liquid cells dirty so lava/water flow.
    grid_.ScheduleAllLiquidsDirty();
    // Generate used SetCell under batchFlag — region dirty may be incomplete.
    // Force every resident XZ column dirty so EnsureRegionMeshes builds geometry
    // (Test/partial windows showed solid physics but empty mesh until a neighbour edit).
    {
        int rxCount = (grid_.sizeX + 15) / 16;
        int rzCount = (grid_.sizeZ + 15) / 16;
        for (int rz = 0; rz < rzCount; ++rz)
            for (int rx = 0; rx < rxCount; ++rx)
                grid_.MarkColumnAndNeighborsDirty(grid_.originX + rx * 16,
                                                  grid_.originZ + rz * 16);
    }

    if (grid_.OpenStorage(savePath, true)) {
        // EXPS header first, then column objects (3rd-party order)
        UpdateAndSaveGameHeader();
        grid_.SaveWorld(savePath);
        GAME_LOGI("SaveWorld OK → %s", savePath);
    } else {
        GAME_LOGE("OpenStorage FAILED → %s (world stays in RAM only)", savePath);
    }

    worldTimeMs_ = 8LL * 50304LL;
    timeOfDay_ = (float)worldTimeMs_ / 1209600.f;
    SpawnPlayer();
    // New world: centre window on spawn and fill any void columns (same as load path).
    if (player_) {
        Vector pp = player_->GetPosition();
        Vector look = player_->GetLookDirection();
        if (grid_.IsStreamingWorld()) {
            grid_.SetView(pp.x, pp.z, look.x, look.z);
            while (grid_.HasPendingStreaming())
                grid_.ProcessStreaming(1, look.x, look.z);
            grid_.ProcessColumnVisibility(look.x, look.z);
        }
        grid_.FillMissingResidentColumns(true);
    }
    state_ = GameState::Playing;
    UpdateAndSaveGameSettings(GameState::Playing);
    // Create/play paths in start.scene often omit "hud_* SetVisible 1"; binary shows HUD
    // when entering Playing. Close menus and reveal on-screen controls.
    menuOpen_ = false;
    // Create() sets createScreenshotFrames_ for a one-shot thumb; normal Play does not.
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (p.sceneName == "hud_ui") {
            p.visible = true;
            p.doc.SetAllVisible(true);
            hudLoaded_ = true;
        } else {
            p.visible = false;
            p.doc.SetAllVisible(false);
        }
    }
}

void Game::Update(float frameDt) {
    if (state_ != GameState::Playing) {
        // Title / world-list: keep select_terrain (or HUD fallback) alive
        if (forceWorldSelect_)
            EnsureStartupWorldSelectUI();
        physicsAccum_ = 0.f;
        return;
    }
    // Create-only: one capture after a few rendered frames (not during normal play)
    if (createScreenshotFrames_ > 0) {
        --createScreenshotFrames_;
        if (createScreenshotFrames_ == 0)
            RequestScreenshotCapture();
    }

    // Cap frame dt from Globals.MaxTimestep (ms → seconds). Same rule as binary
    // Scene::Update: MaxTimestep == 0 means do not clamp.
    if (frameDt < 0.f) frameDt = 0.f;
    if (maxTimestepMs_ > 0) {
        const float maxDt = (float)maxTimestepMs_ * 0.001f;
        if (frameDt > maxDt) frameDt = maxDt;
    }

    // Binary SimplePlayer::Update @ 0xec9b0: while remaining >= 0.02 run fixed
    // substep, then one residual step. Display Hz must NOT change walk/jump speed.
    static const float kFixedDt = 0.02f;
    static const int kMaxSubsteps = 5; // 100ms of physics max per frame

    // Feed input to player — match binary order:
    //   UpdateRotation (apply look deltas + clamp/wrap)
    //   FixedUpdate / movement (fixed substeps)
    //   UpdateCameraTransform (GetRotationVectors → Camera basis + eye)
    if (player_) {
        if (input_.ConsumeMenuAction()) OpenMenu();
        if (!menuOpen_) {
            float ldx = input_.GetLookDeltaX();
            float ldy = -input_.GetLookDeltaY();
            if (scene_.playerSet.flipXRotation) ldx = -ldx;
            if (scene_.playerSet.flipYRotation) ldy = -ldy;
            player_->UpdateRotation(ldx, ldy);
            input_.ConsumeLookDelta();
            player_->SetMoveInput(input_.GetMoveForward(), input_.GetMoveStrafe(), input_.GetJump());
            // Binary EntityPlayer::Update @ 0x5d290 each frame:
            //   TracePoint (always) → AddOrDeleteBlock (while flags held).
            player_->TracePoint();
            if (input_.IsBreakHeld()) {
                playerSet_.SetBreakAction(true);
                TryBreakBlock();
            }
            if (input_.IsPlaceHeld()) {
                playerSet_.SetPlaceAction(true);
                TryPlaceBlock(GetSelectedBlockType());
            }
            if (input_.ConsumeActivateAction()) {
                playerSet_.SetActivateAction(true);
                TryActivateBlock();
            }
            (void)input_.ConsumeBreakAction();
            (void)input_.ConsumePlaceAction();

            physicsAccum_ += frameDt;
            int steps = 0;
            while (physicsAccum_ >= kFixedDt && steps < kMaxSubsteps) {
                player_->FixedUpdate(kFixedDt);
                physicsAccum_ -= kFixedDt;
                ++steps;
            }
            // Residual step (binary applies remaining fraction once)
            if (physicsAccum_ > 1e-5f && steps < kMaxSubsteps) {
                player_->FixedUpdate(physicsAccum_);
                physicsAccum_ = 0.f;
            } else if (steps >= kMaxSubsteps) {
                // Drop leftover time after hitch so we don't catch-up forever
                physicsAccum_ = 0.f;
            }
            player_->FixedPostUpdate();
            playerSet_.ClearActionFlags();

            // Stream window with player (binary ProcessChunk / SetView)
            if (grid_.IsStreamingWorld()) {
                const Vector& pp = player_->GetPosition();
                Vector look = player_->GetLookDirection();
                grid_.SetView(pp.x, pp.z, look.x, look.z);
                // Drain 1 column/frame + visibility (kiloblocks ProcessChunk)
                grid_.ProcessStreaming(1, look.x, look.z);
            }
            crosshairHit_ = player_->GetHitTrace();
        } else {
            input_.ConsumeLookDelta();
            player_->SetMoveInput(0.f, 0.f, false);
            crosshairHit_.Clear();
            physicsAccum_ = 0.f;
        }
        fluidAnim.Update(frameDt > 0.f ? frameDt : kFixedDt);
        input_.EndFrame();
        player_->UpdateCameraTransform(camera_);
    }
    UpdateTime();
    UpdateSkyBox();
    UpdateHUDUI();
    UpdateScreenMessages();
}

void Game::SpawnPlayer() {
    // kiloblocks/binary: position + xRotation/yRotation come from EXPS header when
    // loading a save. Only brand-new worlds use generator start + surface scan.
    // headerLoaded_ is the only gate — never reuse a previous world's pose for a
    // brand-new Create (headerLoaded_ is forced false on the new-world path).
    // Create/forceNew must never reuse EXPS pose even if a probe raced.
    const bool fromHeader = !forceNewWorld_ && headerLoaded_ &&
                            header_.magic == GameHeader::kMagic;

    float px = 0.f, py = 64.f, pz = 0.f;
    float yaw = 0.f, pitch = 0.f;

    auto isSolid = [&](int bx, int by, int bz) -> bool {
        int idx = grid_.CoordToIndex(bx, by, bz);
        if (idx < 0) return false;
        unsigned char t = grid_.cellTypes[(size_t)idx];
        return t != 0 && t != 5 && t != 11 && t != 10 && t != 20
            && t != 12 && t != 13 && t != 14 && t != 17 && t != 18;
    };

    auto snapToSurface = [&](int x, int y, int z) -> int {
        int maxY = (int)grid_.worldMax.y - 2;
        int minY = (int)grid_.worldMin.y + 1;
        if (maxY <= minY) maxY = grid_.originY + (grid_.sizeY > 2 ? grid_.sizeY - 2 : 1);
        if (minY < grid_.originY) minY = grid_.originY;
        if (y < minY) y = minY;
        if (y > maxY) y = maxY;
        // If the column under feet is still void (not generated / not loaded),
        // search upward from bedrock for the first solid then stand on it.
        bool columnHasSolid = false;
        for (int sy = minY; sy <= maxY; ++sy) {
            if (isSolid(x, sy, z)) { columnHasSolid = true; break; }
        }
        if (!columnHasSolid) {
            // Prefer generator ground estimate so we do not spawn at y=0 under a
            // still-streaming column (Create from menu showed under-world spawn).
            int gy = y;
            if (terrainType_ == TerrainType::Flat)
                gy = genFlat_.GetGroundLevel(x, z);
            else if (terrainType_ == TerrainType::Test)
                gy = genTest_.GetGroundLevel(x, z);
            else if (terrainType_ == TerrainType::Earth)
                gy = genEarth_.GetGroundLevel(x, z);
            else if (terrainType_ == TerrainType::Shore)
                gy = genShore_.GetGroundLevel(x, z);
            if (gy < minY) gy = minY;
            if (gy > maxY) gy = maxY;
            return gy + 1; // feet above estimated surface
        }
        while (y < maxY && isSolid(x, y, z)) ++y;
        while (y > minY && !isSolid(x, y - 1, z)) --y;
        if (isSolid(x, y, z)) ++y;
        if (y + 1 < maxY && isSolid(x, y + 1, z)) ++y;
        return y;
    };

    bool headerPoseIsFeet = false; // true if yBroken rescue already produced feet Y
    if (fromHeader) {
        // EXPS stores binary eye-origin position (LocalBBox.Min.y ≈ -1.5).
        // EntityPlayer is feet-origin — convert after ApplyPlayerSetConfig.
        px = header_.position[0];
        py = header_.position[1]; // temporary eye Y; converted below unless rescued
        pz = header_.position[2];
        pitch = header_.xRotation;
        yaw = header_.yRotation;
        const float yMin = (float)grid_.worldMin.y - 64.f;
        const float yMax = (float)grid_.worldMax.y + 64.f;
        const bool yBroken = !(py > yMin && py < yMax) ||
                             std::isnan(py) || std::isinf(py) ||
                             std::isnan(px) || std::isnan(pz);
        if (yBroken) {
            int hx = (int)std::floor(px);
            int hz = (int)std::floor(pz);
            int hy = (int)std::floor(py);
            if (std::isnan(px) || std::isinf(px)) hx = 0;
            if (std::isnan(pz) || std::isinf(pz)) hz = 0;
            hy = snapToSurface(hx, hy, hz);
            px = (float)hx + 0.5f;
            py = (float)hy;
            pz = (float)hz + 0.5f;
            headerPoseIsFeet = true;
        }
    } else {
        int x = 0, y = 64, z = 0;
        bool got = false;
        if (terrainType_ == TerrainType::Earth) got = genEarth_.GetStartPosition(x, y, z);
        else if (terrainType_ == TerrainType::Shore) got = genShore_.GetStartPosition(x, y, z);
        else if (terrainType_ == TerrainType::Test) got = genTest_.GetStartPosition(x, y, z);
        else got = genFlat_.GetStartPosition(x, y, z);
        if (!got) {
            x = 0; z = 0;
            y = grid_.originY + (grid_.sizeY > 0 ? grid_.sizeY / 2 : 64);
        }
        // GetStartPosition is in block Y (originY=0 space). Never add originY twice.
        if (y < grid_.originY) y = grid_.originY;
        if (y >= grid_.originY + grid_.sizeY)
            y = grid_.originY + (grid_.sizeY > 1 ? grid_.sizeY / 2 : 0);

        y = snapToSurface(x, y, z);
        // Internal EntityPlayer is feet-origin. snapToSurface returns stand-on Y.
        px = (float)x + 0.5f;
        py = (float)y;
        pz = (float)z + 0.5f;
        yaw = 0.f;
        pitch = 0.f;
    }

    if (!player_) {
        player_ = new EntityPlayer(&playerSet_);
        playerSet_.SetLocalPlayer(player_);
    }
    player_->SetGrid(&grid_);
    playerSet_.ApplyToLocalPlayer();
    // Binary EXPS Y = eye; our physics Y = feet. eyeHeight ≈ -LocalBBox.Min.y (1.5).
    if (fromHeader && !headerPoseIsFeet) {
        const float eyeH = player_->GetEyeHeight();
        py = py - eyeH;
    }
    // Force pose after Apply — previous world residual must not stick.
    player_->SetPosition(Vector(px, py, pz));
    player_->SetYawPitch(yaw, pitch);
    player_->Init(); // clears residual velocity from previous world
    player_->SetPosition(Vector(px, py, pz)); // re-apply after Init
    player_->SetYawPitch(yaw, pitch);
    // Keep header_ in binary/EXPS eye-frame so list UI and original stay consistent.
    header_.position[0] = px;
    header_.position[1] = py + player_->GetEyeHeight();
    header_.position[2] = pz;
    header_.xRotation = pitch;
    header_.yRotation = yaw;
    header_.magic = GameHeader::kMagic;
    if (scene_.camera.present) {
        camera_.SetPerspective(scene_.camera.fieldOfView, 1.777f, scene_.camera.nearPlane);
        camera_.SetFarPlane(scene_.camera.farPlane);
    } else {
        camera_.SetPerspective(90.f, 1.777f, 0.025f);
        camera_.SetFarPlane(350.f);
    }
    player_->UpdateCameraTransform(camera_);
}

void Game::OnForeground() {}
void Game::OnBackground() {}


// Local helpers (defined later with settings UI)
static Game::UIPanel* FindPanelBySceneName(std::vector<Game::UIPanel>& panels, const char* name);
static void SetPanelElementText(Game::UIPanel* panel, const char* elemName, const char* text);

void Game::SelectTerrainType(TerrainType t) {
    // Game::SelectTerrainType @ 0x65de0
    // ShowElement on terrain_options_ui by type (binary 0x65fd4..0x6614f):
    //   Flat(1): flat_ground_level / _i / _v
    //   Test(2): test_ground_level* + test_flying_blocks*
    //   Earth(0): those groups hidden
    // then UpdateTerrainSize / Update*Ground / UpdateTestFlyingBlocks.
    terrainType_ = t;
    const char* key = "/TerrainTypeEarth/Earth";
    switch (t) {
        case TerrainType::Flat: key = "/TerrainTypeFlat/Flat"; break;
        case TerrainType::Test: key = "/TerrainTypeTest/Test"; break;
        case TerrainType::Shore: key = "/TerrainTypeShore/Shore"; break;
        case TerrainType::Earth: key = "/TerrainTypeEarth/Earth"; break;
        default: break;
    }
    std::string typeName = Localization::Instance().Localize(key);
    std::string head = Localization::Instance().Localize("/TerrainType/Terrain Type: ");
    std::string full = head + typeName;

    const bool showFlat = (t == TerrainType::Flat); // type == 1
    const bool showTest = (t == TerrainType::Test); // type == 2
    // Shared terrain_size: Earth / Flat / Shore only (binary). Test uses its own
    // test_terrain_size group so other generators stay unchanged.
    const bool showSize = (t != TerrainType::Test);

    auto showGroup = [](UIDocument& doc, const char* base, bool vis) {
        if (UIElement* e = doc.Find(base)) e->visible = vis;
        std::string i = std::string(base) + "_i";
        std::string v = std::string(base) + "_v";
        if (UIElement* e = doc.Find(i.c_str())) e->visible = vis;
        if (UIElement* e = doc.Find(v.c_str())) e->visible = vis;
    };

    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (p.sceneName.find("new_terrain") != std::string::npos) {
            if (UIElement* e = p.doc.Find("terrain_type"))
                e->text = full;
        }
        if (p.sceneName.find("terrain_options") != std::string::npos
            || p.sceneName.find("new_terrain") != std::string::npos) {
            showGroup(p.doc, "flat_ground_level", showFlat);
            showGroup(p.doc, "test_ground_level", showTest);
            showGroup(p.doc, "test_flying_blocks", showTest);
            showGroup(p.doc, "test_terrain_size", showTest);
            showGroup(p.doc, "terrain_size", showSize);
        }
    }

    UpdateTerrainSize();
    UpdateTestGroundLevel();
    UpdateTestFlyingBlocks();
}

void Game::UpdateTerrainType() {
    UpdateParameter("UpdateTerrainType");
}

// Game::UpdateTerrainSize @ 0x65c90
// index = (int)((1-v)*(n-1) + 0.5); clamp; sprintf(*_v, "%d", table[i].x)
// Vertical slider: v=0 at TOP → index n-1 → 4096; v=1 at BOTTOM → 128.
// Test uses dedicated test_terrain_size (same table / mapping); shared terrain_size
// stays Earth/Flat/Shore only.
void Game::UpdateTerrainSize() {
    const int (*table)[3] = ActiveWorldSizeTable();
    const bool isTest = (terrainType_ == TerrainType::Test);
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        UIElement* s = nullptr;
        const char* valueName = "terrain_size_v";
        if (isTest) {
            s = p.doc.Find("test_terrain_size");
            if (!s) s = p.doc.Find("test_terrain_size_i");
            valueName = "test_terrain_size_v";
        } else {
            s = p.doc.Find("terrain_size");
            if (!s) s = p.doc.Find("terrain_size_i");
        }
        if (!s || s->type != UIElement::Type::Slider) continue;
        float v = s->currentValue;
        if (v < 0.f) v = 0.f;
        if (v > 1.f) v = 1.f;
        // Binary: (1 - local_64) * (n-1) + 0.5
        int idx = (int)((1.f - v) * (float)(kWorldSizeCount - 1) + 0.5f);
        if (idx < 0) idx = 0;
        if (idx >= kWorldSizeCount) idx = kWorldSizeCount - 1;
        terrainSizeIndex_ = idx;
        int dim = table[idx][0]; // X
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%d", dim);
        if (UIElement* lab = p.doc.Find(valueName))
            lab->text = buf;
    }
}

// Game::UpdateTestFlyingBlocks @ 0x65900 / kiloblocks:
//   value = 1 - slider; testFlyingBlocks_ = value; label "%d %%"
// Previous RE only refreshed the label → Create always used default 0.5f.
void Game::UpdateTestFlyingBlocks() {
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        UIElement* s = p.doc.Find("test_flying_blocks");
        if (!s) s = p.doc.Find("test_flying_blocks_i");
        if (!s || s->type != UIElement::Type::Slider) continue;
        float v = s->currentValue;
        if (v < 0.f) v = 0.f;
        if (v > 1.f) v = 1.f;
        // Vertical more-slider: v=0 top → 100%, v=1 bottom → 0%
        float mapped = 1.f - v;
        testFlyingBlocks_ = mapped;
        int pct = (int)(mapped * 100.f + 0.5f);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%d %%", pct);
        if (UIElement* lab = p.doc.Find("test_flying_blocks_v"))
            lab->text = buf;
    }
}

// Game::UpdateFlatGroundLevel @ 0x65b40 / UpdateTestGroundLevel @ kiloblocks:
//   value = 1 - slider; store 0..1 into *GroundLevel_; label absolute height.
// MUST write members — generators read them in Play/Create Init().
//
// BUG (fixed): label used maxLevel = table[Y]/2 while TerrainGeneratorFlat/Test::Init
// uses SliderLevel(4, sizeY-4, slider). UI said e.g. 34, world generated at 64 →
// Flat "settings look wrong". Label now matches generator exactly.
void Game::UpdateTestGroundLevel() {
    const int (*table)[3] = ActiveWorldSizeTable();
    auto sliderLevel = [](int minL, int maxL, float slider) -> int {
        int level = (int)((float)(maxL - minL) * slider + 0.5f) + minL;
        if (level < minL) level = minL;
        if (level > maxL) level = maxL;
        return level;
    };
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        {
            UIElement* s = p.doc.Find("flat_ground_level");
            if (!s) s = p.doc.Find("flat_ground_level_i");
            if (s && s->type == UIElement::Type::Slider) {
                float v = s->currentValue;
                if (v < 0.f) v = 0.f;
                if (v > 1.f) v = 1.f;
                float mapped = 1.f - v; // top → high ground
                flatGroundLevel_ = mapped;
                int idx = terrainSizeIndex_;
                if (idx < 0) idx = 0;
                if (idx >= kWorldSizeCount) idx = kWorldSizeCount - 1;
                int sizeY = table[idx][1];
                if (sizeY < 16) sizeY = 128;
                // Match binary/kiloblocks Flat: SliderLevel(4, sizeY/2, slider)
                int minL = 4;
                int maxL = sizeY / 2;
                if (maxL < minL) maxL = minL;
                int h = sliderLevel(minL, maxL, mapped);
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%d", h);
                if (UIElement* lab = p.doc.Find("flat_ground_level_v"))
                    lab->text = buf;
            }
        }
        {
            UIElement* s = p.doc.Find("test_ground_level");
            if (!s) s = p.doc.Find("test_ground_level_i");
            if (s && s->type == UIElement::Type::Slider) {
                float v = s->currentValue;
                if (v < 0.f) v = 0.f;
                if (v > 1.f) v = 1.f;
                float mapped = 1.f - v;
                testGroundLevel_ = mapped;
                // Match binary/kiloblocks Test: SliderLevel(2, 0x2e, slider) — fixed max 46
                int minL = 2;
                int maxL = 0x2e;
                int h = sliderLevel(minL, maxL, mapped);
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%d", h);
                if (UIElement* lab = p.doc.Find("test_ground_level_v"))
                    lab->text = buf;
            }
        }
    }
}

// Game::Create @ 0x6a850 — DSL "Game CreateElement"
void Game::Create() {
    // Persist the world we are leaving BEFORE changing activeSaveSlot_.
    // Old code set activeSaveSlot_ first, so Play() skipped SaveWorld and the
    // previous slot could be left dirty; Create then sometimes reopened the
    // same path / residual header pose.
    if (state_ == GameState::Playing && activeSaveSlot_ >= 0 &&
        activeSaveSlot_ < kNumSaveSlots) {
        SaveWorld(activeSaveSlot_);
    }

    // 3rd-party: freeSlot_ from last EnterGameList scan, else first free 0..99
    int freeSlot = freeSlot_;
    if (freeSlot >= kNumSaveSlots) {
        freeSlot = 0;
        for (; freeSlot < kNumSaveSlots; ++freeSlot) {
            char path[512];
            GetSaveName(path, "save%02d.dat", freeSlot);
            FILE* f = std::fopen(path, "rb");
            if (!f) break;
            std::fclose(f);
        }
        if (freeSlot >= kNumSaveSlots) freeSlot = 0;
    }
    forceWorldSelect_ = false;
    RemoveSaveFiles(freeSlot);
    // Wipe header so SpawnPlayer cannot see a previous world's pose even for
    // one frame, and force Play to skip fopen probe entirely.
    header_ = GameHeader();
    header_.magic = 0;
    headerLoaded_ = false;
    forceNewWorld_ = true;
    activeSaveSlot_ = freeSlot;
    GAME_LOGI("Create slot=%d terrainSizeIndex=%d files=%s",
              freeSlot, terrainSizeIndex_, Assets::FilesPath());
    Play(freeSlot, /*forceNew=*/true);
    forceNewWorld_ = false;
    // One thumb after first rendered frames — only for brand-new worlds
    createScreenshotFrames_ = 5;
    UpdateAndSaveGameHeader();
    UpdateAndSaveGameSettings(state_);
    if (!SaveWorld(activeSaveSlot_))
        GAME_LOGE("SaveWorld FAILED slot=%d", activeSaveSlot_);
    else
        GAME_LOGI("SaveWorld OK slot=%d", activeSaveSlot_);
}

void Game::CreateElement() { Create(); }

bool Game::SkipStorageHeader(FileStream& fs) {
    // 3rd-party Game::SkipStorageHeader — after this, stream is at EXPS GameHeader
    if (!fs.IsOpen()) return false;
    int pos = fs.Tell();
    uint32_t magic = 0;
    fs.Ser(magic);
    if (magic == (uint32_t)GameHeader::kMagic) {
        fs.Seek(pos); // raw 1.x EXPS at file start
        return true;
    }
    if (magic != kStorageMagicEXP1) {
        fs.Seek(pos);
        return false;
    }
    // EXP1 page-0 header is 0x1c bytes total; we already read 4
    int32_t rest[6] = {};
    fs.Read(rest, (int)sizeof(rest));
    // header[6] at file +0x18 must be non-zero (object present)
    return rest[5] != 0;
}

bool Game::LoadGameHeaderFromSaveFile(const char* path, GameHeader& out, int* outSize) {
    out = GameHeader();
    FileStream fs;
    if (!fs.Open(path, FileStream::Mode::Read)) return false;
    if (outSize) *outSize = fs.Size();
    if (!SkipStorageHeader(fs)) {
        // Try StorageFile B-tree header object (our write path)
        fs.Close();
        StorageFile st;
        if (!st.Open(path, 0x400)) return false;
        if (!st.BeginTransaction()) { st.Close(); return false; }
        uint8_t raw[512];
        int sz = (int)sizeof(raw);
        bool ok = st.GetHeaderObject(raw, sz) && sz > 12;
        st.CancelTransaction();
        st.Close();
        if (!ok) return false;
        std::vector<uint8_t> blob(raw, raw + sz);
        MemStream ms(blob, false);
        LoadGameHeader(out, ms);
        return out.magic == GameHeader::kMagic;
    }
    LoadGameHeader(out, fs);
    fs.Close();
    return out.magic == GameHeader::kMagic;
}

int Game::ScanSaveSlots() {
    // Lightweight existence scan (no header parse) — used by InitUI force-select
    gameListSlots_.clear();
    for (int slot = 0; slot < kNumSaveSlots; ++slot) {
        char path[512];
        GetSaveName(path, "save%02d.dat", slot);
        FILE* f = std::fopen(path, "rb");
        if (f) {
            std::fclose(f);
            gameListSlots_.push_back(slot);
        }
    }
    gameListCount_ = (int)gameListSlots_.size();
    return gameListCount_;
}

void Game::LeaveGameList() {
    gameList_.clear();
    gameListSlots_.clear();
    gameListCount_ = 0;
    SetPanelVisiblePattern("select_terrain_*", false);
    SetPanelVisiblePattern("terrain_info_*", false);
    SetPanelVisiblePattern("delete_terrain_*", false);
    SetPanelVisiblePattern("new_terrain_*", false);
    SetPanelVisiblePattern("terrain_options_*", false);
    // Playing → in-game pause menu (menu_ui). Title (!Playing) → start_ui.
    // Never dump a mid-play player onto the cold-start title screen.
    if (state_ == GameState::Playing) {
        OpenMenu();
        return;
    }
    ShowStartScreen();
}

void Game::EnterGameList() {
    // Persist any completed capture (kiloblocks Stop → SaveScreenshot)
    if (screenshotValid_)
        SaveScreenshot();
    // Full column + header flush (same as OpenMenu / Stop)
    if (state_ == GameState::Playing && activeSaveSlot_ >= 0 &&
        activeSaveSlot_ < kNumSaveSlots) {
        SaveWorld(activeSaveSlot_);
    }
    // new_terrain may have left a draft generator on terrainType_ — restore so
    // list labels / any residual path match the open world, not the draft.
    if (state_ == GameState::Playing)
        RestoreActiveWorldUiIdentity();
    // And request a fresh one if still Playing (async → next Frame)
    RequestScreenshotCapture();

    // 3rd-party EnterGameList — full GameItem scan + sort by modificationTime
    gameList_.clear();
    gameListSlots_.clear();
    freeSlot_ = kNumSaveSlots;
    gameListIndex_ = 0;
    bool used[kNumSaveSlots] = {};

    for (int slot = 0; slot < kNumSaveSlots; ++slot) {
        char path[512];
        GetSaveName(path, "save%02d.dat", slot);
        FILE* probe = std::fopen(path, "rb");
        if (!probe) continue;
        std::fclose(probe);

        GameItem item;
        item.slot = slot;
        int fsz = 0;
        if (!LoadGameHeaderFromSaveFile(path, item.header, &fsz)) {
            item.header = GameHeader();
            // filetime fallback
            item.header.creationTime = item.header.modificationTime = (int)std::time(nullptr);
        }
        item.size = fsz;
        gameList_.push_back(item);
        gameListSlots_.push_back(slot);
        used[slot] = true;
    }

    std::stable_sort(gameList_.begin(), gameList_.end(),
                     [](const GameItem& a, const GameItem& b) {
                         return a.header.modificationTime > b.header.modificationTime;
                     });
    gameListSlots_.clear();
    for (const auto& it : gameList_) gameListSlots_.push_back(it.slot);
    gameListCount_ = (int)gameList_.size();

    // Prefer active / current slot
    for (int i = 0; i < gameListCount_; ++i) {
        if (gameList_[(size_t)i].slot == activeSaveSlot_) {
            gameListIndex_ = i;
            break;
        }
    }
    if (gameListIndex_ < 0) gameListIndex_ = 0;
    if (gameListCount_ > 0 && gameListIndex_ >= gameListCount_)
        gameListIndex_ = gameListCount_ - 1;

    freeSlot_ = kNumSaveSlots;
    for (int s = 0; s < kNumSaveSlots; ++s) {
        if (!used[s]) { freeSlot_ = s; break; }
    }

    // Hide everything except select_terrain. Use substring match so we do not
    // depend solely on wildcard patterns (panel names from start.scene).
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        const bool isSelect = p.sceneName.find("select_terrain") != std::string::npos;
        const bool isInfo = p.sceneName.find("terrain_info") != std::string::npos;
        p.visible = isSelect;
        p.doc.SetAllVisible(isSelect);
        if (isInfo) {
            p.visible = false;
            p.doc.SetAllVisible(false);
        }
    }
    menuOpen_ = true;
    input_.SetMenuMode(true);
    // Layout first so screenshot/play screenRect are valid for text placement.
    for (auto& p : uiPanels_) {
        if (!p.visible || !p.loaded) continue;
        if (p.sceneName.find("select_terrain") != std::string::npos)
            p.doc.ResolveAll((float)screenW_, (float)screenH_);
    }
    UpdateGameListUI();
    // Second resolve after visibility toggles on prev/next
    for (auto& p : uiPanels_) {
        if (!p.visible || !p.loaded) continue;
        if (p.sceneName.find("select_terrain") != std::string::npos)
            p.doc.ResolveAll((float)screenW_, (float)screenH_);
    }
    GAME_LOGI("EnterGameList count=%d free=%d index=%d force=%d panels=%d",
              gameListCount_, freeSlot_, gameListIndex_, forceWorldSelect_ ? 1 : 0,
              (int)uiPanels_.size());
}

void Game::ShowStartScreen() {
    // Title: only start_ui. Empty-area does not dismiss (no frame* on start_ui;
    // forceWorldSelect_ blocks miss → CloseMenu path into void).
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        const bool on = (p.sceneName == "start_ui");
        p.visible = on;
        p.doc.SetAllVisible(on);
    }
    bool any = false;
    for (const auto& p : uiPanels_)
        if (p.visible) any = true;
    if (!any)
        SetPanelVisiblePattern("start_*", true);
    SetPanelVisiblePattern("hud_*", false);
    SetPanelVisiblePattern("menu_*", false);
    SetPanelVisiblePattern("select_terrain_*", false);
    SetPanelVisiblePattern("new_terrain_*", false);
    SetPanelVisiblePattern("terrain_options_*", false);
    SetPanelVisiblePattern("terrain_info_*", false);
    SetPanelVisiblePattern("options_*", false);
    SetPanelVisiblePattern("delete_terrain_*", false);
    menuOpen_ = true;
    input_.SetMenuMode(true);
    for (auto& p : uiPanels_) {
        if (p.visible && p.loaded)
            p.doc.ResolveAll((float)screenW_, (float)screenH_);
    }
    GAME_LOGI("ShowStartScreen panels=%d", (int)uiPanels_.size());
}

void Game::EnsureStartupWorldSelectUI() {
    // Only while not in a world. Prefer start_ui; if a sub-menu is already up
    // (select / new / options), leave it. If nothing is visible → start_ui,
    // then HUD fallback.
    if (state_ == GameState::Playing) return;

    bool anyNonHud = false;
    bool startUp = false;
    UIPanel* hudPanel = nullptr;
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (p.sceneName == "hud_ui") {
            hudPanel = &p;
            continue;
        }
        if (p.visible) anyNonHud = true;
        if (p.visible && p.sceneName == "start_ui") startUp = true;
    }

    if (anyNonHud)
        return;

    // Nothing visible — restore title
    ShowStartScreen();
    for (const auto& p : uiPanels_) {
        if (p.visible && p.sceneName != "hud_ui") {
            startUp = true;
            anyNonHud = true;
            break;
        }
    }
    if (anyNonHud) {
        GAME_LOGI("EnsureStartupWorldSelectUI: re-showed start_ui");
        return;
    }

    if (hudPanel) {
        hudPanel->visible = true;
        hudPanel->doc.SetAllVisible(true);
        menuOpen_ = false;
        input_.SetMenuMode(false);
        GAME_LOGI("EnsureStartupWorldSelectUI: fallback HUD (no start panel)");
    } else if (hudLoaded_) {
        hud_.SetAllVisible(true);
        menuOpen_ = false;
        GAME_LOGI("EnsureStartupWorldSelectUI: fallback legacy HUD");
    }
}

static void TimeStrLocal(char* out, int outSz, int unixTime) {
    // Binary TimeStr @ 0x76ff0 — formats timestamp for save list labels
    if (!out || outSz < 8) return;
    if (unixTime <= 0) {
        std::snprintf(out, (size_t)outSz, "—");
        return;
    }
    time_t t = (time_t)unixTime;
    struct tm tmv;
#if defined(_WIN32)
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    std::snprintf(out, (size_t)outSz, "%04d-%02d-%02d %02d:%02d",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min);
}

void Game::UpdateGameListUI() {
    // 3rd-party UpdateGameListUI — elements on select_terrain_ui + terrain_info_ui
    auto findEl = [&](const char* panelKey, const char* elem) -> UIElement* {
        for (auto& p : uiPanels_) {
            if (!p.loaded) continue;
            if (p.sceneName.find(panelKey) == std::string::npos) continue;
            if (UIElement* e = p.doc.Find(elem)) return e;
        }
        return nullptr;
    };
    auto setText = [&](const char* panelKey, const char* elem, const std::string& text) {
        if (UIElement* e = findEl(panelKey, elem)) e->text = text;
    };
    auto setVis = [&](const char* panelKey, const char* elem, bool vis) {
        if (UIElement* e = findEl(panelKey, elem)) e->visible = vis;
    };

    UIElement* frame = findEl("select_terrain", "frame");
    UIElement* play = findEl("select_terrain", "play");
    UIElement* file = findEl("select_terrain", "file");
    UIElement* prev = findEl("select_terrain", "prev");
    UIElement* next = findEl("select_terrain", "next");
    UIElement* screenshot = findEl("select_terrain", "screenshot");
    UIElement* values = findEl("terrain_info", "values");
    UIElement* delBtn = findEl("terrain_info", "delete");
    UIElement* labels = findEl("terrain_info", "labels");

    if (gameList_.empty()) {
        if (frame)
            frame->text = Localization::Instance().Localize(
                "/NoSavedGames/There are no saved games.");
        if (play) { play->visible = false; play->text.clear(); }
        if (file) file->visible = false;
        if (prev) prev->visible = false;
        if (next) next->visible = false;
        if (screenshot) screenshot->visible = false;
        if (values) { values->visible = false; values->text.clear(); }
        if (delBtn) delBtn->visible = false;
        if (labels) labels->visible = false;
        return;
    }

    if (gameListIndex_ < 0) gameListIndex_ = 0;
    if (gameListIndex_ >= (int)gameList_.size())
        gameListIndex_ = (int)gameList_.size() - 1;
    const GameItem& item = gameList_[(size_t)gameListIndex_];
    const GameHeader& hdr = item.header;
    const bool hasHdr = (hdr.magic == GameHeader::kMagic);

    if (frame) frame->text.clear(); // title empty when list non-empty (3rd-party)
    if (screenshot) {
        screenshot->visible = true;
        // Always drop bindings first so a missing DDS cannot keep the previous
        // world's GPU texture on this element.
        screenshot->styleDefault.texture = nullptr;
        screenshot->stylePressed.texture = nullptr;
        screenshot->styleSelected.texture = nullptr;
        screenshot->styleSelectedPressed.texture = nullptr;
        char ddsPath[512];
        GetSaveName(ddsPath, "save%02d.dds", item.slot);
        bool loaded = false;
        // Prefer on-disk DDS (authoritative per-slot thumb)
        {
            ScreenshotImage img;
            if (LoadDDS(ddsPath, img) && img.width > 0)
                loaded = listThumbTex_.LoadFromARGB(img.width, img.height, img.pixels.data());
        }
        // RAM fallback ONLY when buffer was captured for THIS slot AND file missing
        // (e.g. just captured this frame before SaveDDS landed). Never reuse a
        // buffer whose screenshotSlot_ was merely reassigned on Play().
        if (!loaded && screenshot_.width > 0 && !screenshot_.pixels.empty()
            && screenshotSlot_ == item.slot && screenshotValid_) {
            loaded = listThumbTex_.LoadFromARGB(screenshot_.width, screenshot_.height,
                                                screenshot_.pixels.data());
        }
        if (loaded) {
            listThumbTex_.EnsureUploaded();
            listThumbSlot_ = item.slot;
            screenshot->type = UIElement::Type::TextureView;
            screenshot->styleDefault.texture = &listThumbTex_;
            screenshot->stylePressed.texture = &listThumbTex_;
            screenshot->styleSelected.texture = &listThumbTex_;
            screenshot->styleSelectedPressed.texture = &listThumbTex_;
        } else {
            listThumbSlot_ = -1;
        }
    }
    if (file) {
        file->visible = true;
        char nm[32];
        std::snprintf(nm, sizeof(nm), "save%02d.dat", item.slot);
        file->text = nm;
    }
    if (play) {
        play->visible = true;
        play->hitTest = true;
        // Date / index must sit BELOW the screenshot preview, not over it.
        // Design TextPosition (0,166) + center align lands mid-play and collides
        // with the centred screenshot (330×198 inside 398×266 play).
        play->textAlignX = 0.5f;
        play->textAlignY = 0.f; // top of text = play.y + textPosY
        play->textPosX = 0.f;
        float textPosY = 0.f;
        if (screenshot && screenshot->screenRect.h > 0.f && play->screenRect.h > 0.f) {
            // Screen-space: just under the preview, still inside play
            float shotBottom = screenshot->screenRect.y + screenshot->screenRect.h;
            float playTop = play->screenRect.y;
            float playBot = playTop + play->screenRect.h;
            textPosY = shotBottom - playTop + 6.f;
            // Keep a line of text inside the play button
            float maxPos = playBot - playTop - 28.f;
            if (textPosY > maxPos) textPosY = maxPos;
            if (textPosY < 0.f) textPosY = 0.f;
        } else {
            // Fallback before first layout: bottom band of play
            float ph = play->screenRect.h > 0.f ? play->screenRect.h
                                                : (play->sizeH > 0.f ? play->sizeH : 266.f);
            textPosY = ph * 0.78f;
        }
        play->textPosY = textPosY;
        char tmod[64];
        TimeStrLocal(tmod, (int)sizeof(tmod), hdr.modificationTime);
        char text[128];
        std::snprintf(text, sizeof(text), "%s  (%d/%d)", tmod,
                      gameListIndex_ + 1, (int)gameList_.size());
        play->text = text;
    }
    // Always keep prev/next hittable when the list has more than one entry.
    // Hide only when there is no neighbour (3rd-party SetVisible).
    if (prev) {
        prev->visible = (gameListIndex_ > 0);
        prev->hitTest = true;
    }
    if (next) {
        next->visible = (gameListIndex_ + 1 < (int)gameList_.size());
        next->hitTest = true;
    }

    // terrain_info: labels + values (creation / mod / size / pos / generator / file / size)
    // EXPS GameHeader.terrainType: 0=Test 1=Flat 2=Earth 3=Shore
    auto terrainTypeLabel = [](int t) -> const char* {
        switch (t) {
            case 0: return "Test";
            case 1: return "Flat";
            case 2: return "Earth";
            case 3: return "Shore";
            default: return "—";
        }
    };
    if (labels) {
        labels->visible = true;
        labels->text =
            "Created:\n"
            "Modified:\n"
            "Size:\n"
            "Position:\n"
            "Generator:\n"
            "File:\n"
            "On disk:";
    }
    if (values) {
        values->visible = true;
        std::string text;
        if (hasHdr) {
            char t0[64], t1[64], line[128];
            TimeStrLocal(t0, (int)sizeof(t0), hdr.creationTime);
            TimeStrLocal(t1, (int)sizeof(t1), hdr.modificationTime);
            text += t0; text += '\n';
            text += t1; text += '\n';
            std::snprintf(line, sizeof(line), "%dx%dx%d",
                          hdr.maxX - hdr.minX, hdr.sizeY, hdr.maxZ - hdr.minZ);
            text += line; text += '\n';
            std::snprintf(line, sizeof(line), "%d, %d, %d",
                          (int)std::floor(hdr.position[0]),
                          (int)std::floor(hdr.position[1]),
                          (int)std::floor(hdr.position[2]));
            text += line; text += '\n';
            text += terrainTypeLabel(hdr.terrainType);
            text += '\n';
        } else {
            text = "---\n---\n---\n---\n---\n";
        }
        char nm[32];
        std::snprintf(nm, sizeof(nm), "save%02d.dat", item.slot);
        text += nm; text += '\n';
        if (item.size >= 1024 * 1024)
            text += std::to_string(item.size / (1024 * 1024)) + " MB";
        else if (item.size >= 1024)
            text += std::to_string(item.size / 1024) + " KB";
        else
            text += std::to_string(item.size) + " B";
        values->text = text;
    }
    if (delBtn) delBtn->visible = true;
    (void)setText;
    (void)setVis;
}

void Game::InsertGame(int, int) {}

// ---------------------------------------------------------------------------
// Graphics / controls settings — recovered from binary (Select* @ 0x636f0..,
// UpdateParameter @ 0x67210, ApplyGraphicsSettings @ 0x641b0).
// Pending fields mirror binary offsets:
//   +0xd30 drawDistance pending, +0x84 applied
//   +0xd34 leavesQuality pending, +0x88 applied
//   +0xd38 clouds pending, +0x8c applied
//   +0xd39 animatedWater pending, +0x8d applied
// ---------------------------------------------------------------------------

static void SetPanelElementText(Game::UIPanel* panel, const char* elemName, const char* text) {
    if (!panel || !panel->loaded || !text) return;
    if (UIElement* e = panel->doc.Find(elemName))
        e->text = text;
}

static Game::UIPanel* FindPanelBySceneName(std::vector<Game::UIPanel>& panels, const char* name) {
    for (auto& p : panels)
        if (p.sceneName == name) return &p;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Settings — dual storage + tables recovered from binary
// Applied: +0x84 draw, +0x88 leaves, +0x8c clouds, +0x8d water
// Pending: +0xd30, +0xd34, +0xd38, +0xd39 (written by Select*)
// Size table @ 0x109e60: per draw-distance {x,y,z} half-extents
// ---------------------------------------------------------------------------

// Game::SelectDrawDistance @ 0x636f0 — writes pending +0xd30, updates UI label
void Game::SelectDrawDistance(DrawDistance d) {
    if ((int)d < 0) d = DrawDistance::Tiny;
    if (d >= DrawDistance::Count) d = DrawDistance::Far;
    drawDistancePending_ = d; // +0xd30
    // Value strings from loc CSV (DrawDistanceTiny/…), not English literals —
    // otherwise RU/PL/JA keep showing "Far", "Fancy" after the localized prefix.
    static const char* kDistKey[] = {
        "/DrawDistanceTiny/Tiny",
        "/DrawDistanceShort/Short",
        "/DrawDistanceNormal/Normal",
        "/DrawDistanceFar/Far"
    };
    int i = (int)d;
    if (i < 0) i = 0; if (i > 3) i = 3;
    auto& loc = Localization::Instance();
    std::string text = loc.Localize("/DrawDistance/Draw Distance: ")
                     + loc.Localize(kDistKey[i]);
    if (UIPanel* p = FindPanelBySceneName(uiPanels_, "graphics_options_ui"))
        SetPanelElementText(p, "draw_distance", text.c_str());
}

// Game::SelectLeavesQuality @ 0x638a0 — pending +0xd34
// Enum Off/Fast/Fancy → CSV HighPerformance/Performance/Quality
// (RU низкое/среднее/высокое, EN High performance/Performance/Quality).
void Game::SelectLeavesQuality(GridData::LeavesQuality q) {
    leavesQualityPending_ = q;
    static const char* kLeavesKey[] = {
        "/HighPerformance/Off",
        "/Performance/Fast",
        "/Quality/Fancy"
    };
    int i = (int)q;
    if (i < 0) i = 0; if (i > 2) i = 2;
    auto& loc = Localization::Instance();
    std::string text = loc.Localize("/LeavesQuality/Leaves: ")
                     + loc.Localize(kLeavesKey[i]);
    if (UIPanel* p = FindPanelBySceneName(uiPanels_, "graphics_options_ui"))
        SetPanelElementText(p, "leaves_quality", text.c_str());
    // Apply to GridData immediately so NeedFace/layer change is visible without
    // waiting for ApplyGraphicsSettings (binary only applies there; SetLeavesQuality
    // marks every region dirty @+0x1a so meshes rebuild next frames).
    if (leavesQualityApplied_ != q) {
        leavesQualityApplied_ = q;
        grid_.SetLeavesQuality(q);
    }
}

// Game::SelectClouds @ 0x63a20 — pending +0xd38
void Game::SelectClouds(bool on) {
    cloudsPending_ = on;
    auto& loc = Localization::Instance();
    std::string text = loc.Localize("/Clouds/Clouds: ")
                     + loc.Localize(on ? "/CloudsOn/On" : "/CloudsOff/Off");
    if (UIPanel* p = FindPanelBySceneName(uiPanels_, "graphics_options_ui"))
        SetPanelElementText(p, "clouds", text.c_str());
}

// Game::SelectAnimatedWater @ 0x63d50 — pending +0xd39
void Game::SelectAnimatedWater(bool on) {
    animatedWaterPending_ = on;
    auto& loc = Localization::Instance();
    std::string text = loc.Localize("/AnimatedWater/Animated water: ")
                     + loc.Localize(on ? "/AnimatedWaterOn/On" : "/AnimatedWaterOff/Off");
    if (UIPanel* p = FindPanelBySceneName(uiPanels_, "graphics_options_ui"))
        SetPanelElementText(p, "animated_water", text.c_str());
}

// Game::EnableClouds @ 0x63b80 — iterate scene Clouds (IsKindOf 5) → SetEnabled
void Game::EnableClouds(bool on) {
    cloudsEnabled_ = on; // applied +0x8c
    // Binary walks ApplicationBase object list; host path: flag consumed by GLApplication
}

// Game::EnableAnimatedWater @ 0x63eb0 — GridModel::SetAnimatedWater on this+0xe7c
void Game::EnableAnimatedWater(bool on) {
    animatedWater_ = on; // applied +0x8d
    SetAnimatedWater(on);
}

// Game::UpdateParameter @ 0x67210
void Game::UpdateParameter(const char* name) {
    if (!name) return;
    if (::strcasecmp(name, "UpdateDrawDistance") == 0) {
        int cur = (int)drawDistancePending_; // +0xd30
        if (cur == 2)
            SelectDrawDistance(DrawDistance::Short);
        else if (cur == 3)
            SelectDrawDistance(DrawDistance::Normal);
        else if (cur == 1)
            SelectDrawDistance(DrawDistance::Tiny);
        else {
            if (screenW_ <= 0x27f)
                SelectDrawDistance(DrawDistance::Normal);
            else
                SelectDrawDistance(DrawDistance::Far);
        }
        return;
    }
    if (::strcasecmp(name, "UpdateLeavesQuality") == 0) {
        int cur = (int)leavesQualityPending_;
        if (cur == 0)
            SelectLeavesQuality(GridData::LeavesQuality::Fast);
        else if (cur == 1)
            SelectLeavesQuality(GridData::LeavesQuality::Fancy);
        else
            SelectLeavesQuality(GridData::LeavesQuality::Off);
        return;
    }
    if (::strcasecmp(name, "UpdateClouds") == 0) {
        SelectClouds(!cloudsPending_);
        return;
    }
    if (::strcasecmp(name, "UpdateAnimatedWater") == 0) {
        SelectAnimatedWater(!animatedWaterPending_);
        return;
    }
    if (::strcasecmp(name, "UpdateTerrainType") == 0) {
        // Cycle Test → Flat → Earth → Shore → Test (3rd-party includes Shore)
        int t = (int)terrainType_;
        if (t == (int)TerrainType::Test)
            SelectTerrainType(TerrainType::Flat);
        else if (t == (int)TerrainType::Flat)
            SelectTerrainType(TerrainType::Earth);
        else if (t == (int)TerrainType::Earth)
            SelectTerrainType(TerrainType::Shore);
        else
            SelectTerrainType(TerrainType::Test);
        return;
    }
    if (false && ::strcasecmp(name, "UpdateTerrainType_DISABLED") == 0) {
        int t = (int)terrainType_;
        if (t == 1)
            SelectTerrainType(TerrainType::Test);
        else if (t == 2)
            SelectTerrainType(TerrainType::Earth);
        else
            SelectTerrainType(TerrainType::Flat);
        return;
    }
    if (::strcasecmp(name, "UpdateSensitivity") == 0) {
        pendingSensitivity_ = sensitivity_;
        return;
    }
    if (::strcasecmp(name, "UpdateScreenSize") == 0) {
        {
            ScreenSizeEnum allowed[3];
            int n = GameUIMetrics::GetAllowed(screenW_, screenH_, allowed);
            if (n < 1) n = 1;
            int idx = 0;
            for (int i = 0; i < n; ++i)
                if ((int)allowed[i] == (int)screenSizeEnum_) { idx = i; break; }
            idx = (idx + 1) % n;
            SelectScreenSize(allowed[idx]);
            pendingScreenSize_ = (int)allowed[idx];
        }
        return;
    }
    if (::strcasecmp(name, "UpdateTimeOfDay") == 0) {
        UpdateTimeOfDay();
        return;
    }
}

void Game::UpdateDrawDistance() { UpdateParameter("UpdateDrawDistance"); }
void Game::UpdateLeavesQuality() { UpdateParameter("UpdateLeavesQuality"); }
void Game::UpdateClouds() { UpdateParameter("UpdateClouds"); }
void Game::UpdateAnimatedWater() { UpdateParameter("UpdateAnimatedWater"); }

// Game::ApplyGraphicsSettings @ 0x641b0
void Game::ApplyGraphicsSettings() {
    bool dirty = false;

    // --- Draw distance change: pending +0xd30 vs applied +0x84 ---
    // Compare against RESIDENT window (sizeX/Z), not logical worldMin/Max.
    // Old path called Resize(±table) which overwrote logical bounds with the
    // draw-distance box, zeroed columns outside the RAM snapshot, and left
    // permanent holes (chunks that never load/generate again).
    if (drawDistancePending_ != drawDistance_) {
        int level = (int)drawDistancePending_;
        if (level < 0) level = 0;
        if (level > 3) level = 3;
        const int nx = s_DrawDistanceSize[level][0];
        const int ny = s_DrawDistanceSize[level][1];
        const int nz = s_DrawDistanceSize[level][2];
        float fx = 0.f, fz = 0.f;
        if (EntityPlayer* pl = playerSet_.GetLocalPlayer()) {
            Vector pp = pl->GetPosition();
            fx = pp.x;
            fz = pp.z;
        } else {
            fx = (float)(grid_.originX + grid_.sizeX / 2);
            fz = (float)(grid_.originZ + grid_.sizeZ / 2);
        }
        bool ok = true;
        if (nx != grid_.sizeX || nz != grid_.sizeZ ||
            (ny > 0 && ny != grid_.sizeY && !grid_.IsStreamingWorld())) {
            ok = grid_.ResizeResidentWindow(nx, ny > 0 ? ny : grid_.sizeY, nz, fx, fz);
        }
        if (ok) {
            drawDistance_ = drawDistancePending_;
            int vd = (nx - 0x20) / 2;
            if (vd < 1) vd = 1;
            grid_.SetViewDistanceCells(vd);
            grid_.InvalidateLighting();
            // Repair any air columns left by prior empty EXP1 objects / interrupted stream
            grid_.FillMissingResidentColumns(true);
            // Force mesh/light rebuild for the new window
            ++worldEpoch_;
        } else {
            // Step down pending levels until resize succeeds
            while (level > 0) {
                --level;
                drawDistancePending_ = (DrawDistance)level;
                const int nx2 = s_DrawDistanceSize[level][0];
                const int ny2 = s_DrawDistanceSize[level][1];
                const int nz2 = s_DrawDistanceSize[level][2];
                if (grid_.ResizeResidentWindow(nx2, ny2 > 0 ? ny2 : grid_.sizeY, nz2, fx, fz)) {
                    drawDistance_ = drawDistancePending_;
                    grid_.SetViewDistanceCells((nx2 - 0x20) / 2);
                    grid_.InvalidateLighting();
                    grid_.FillMissingResidentColumns(true);
                    ++worldEpoch_;
                    ok = true;
                    break;
                }
            }
        }
        dirty = true;
        UpdateSkyBox();
    }

    // --- Leaves: pending +0xd34 vs applied +0x88 ---
    if (leavesQualityPending_ != leavesQualityApplied_) {
        leavesQualityApplied_ = leavesQualityPending_;
        grid_.SetLeavesQuality(leavesQualityApplied_);
        dirty = true;
    }

    // --- Clouds: pending +0xd38 vs applied +0x8c ---
    if (cloudsPending_ != cloudsEnabled_) {
        EnableClouds(cloudsPending_);
        dirty = true;
    }

    // --- Animated water: pending +0xd39 vs applied +0x8d ---
    if (animatedWaterPending_ != animatedWater_) {
        EnableAnimatedWater(animatedWaterPending_);
        dirty = true;
    }

    // Always save settings at end of ApplyGraphics (0x643e2)
    UpdateAndSaveGameSettings(state_);
}

// Game::ApplyGameSettings @ 0x64600
// If TimesOfDay index changed: adjust this+0x40 clock toward selected tick
// (mod 0x127500), then UpdateSkyBox.
void Game::ApplyGameSettings() {
    // Binary: if TimesOfDay index changed, adjust this+0x40 toward selected tick.
    // Read slider + commit clock.
    timeSliderApplyClock_ = true;
    UpdateTimeOfDay();
    timeSliderApplyClock_ = false;
    UpdateSkyBox();
    UpdateAndSaveGameSettings(state_);
}

// Game::ApplyControlsSettings @ 0x64070
// Binary/kiloblocks: scale = value < 1 ? -1/value : value
// (negative EXPG values → positive look scale 1/|value|).
void Game::ApplyTouchSensitivity(float value) {
    // Binary: touchSensitivityScale_ = value < 1 ? -1/value : value
    // Final look: scale * pixelDensityRatio (kiloblocks EntityPlayerSet:
    //   800 / screenWidth). So "1" is not absolute — wider screens feel slower.
    float scale;
    if (value < 1.f) {
        if (value > -1e-6f && value < 1e-6f)
            scale = 1.f;
        else
            scale = -1.f / value;
    } else {
        scale = value;
    }
    float density = 1.f;
    if (screenW_ > 0)
        density = 800.f / (float)screenW_;
    scale *= density;
    if (scale < 0.01f) scale = 0.01f;
    if (scale > 10.f) scale = 10.f;
    input_.SetTouchSensitivity(scale);
}

void Game::ApplyControlsSettings() {
    if ((int)screenSizeEnum_ != pendingScreenSize_) {
        screenSizeDirty_ = true;
        screenSizeEnum_ = static_cast<ScreenSizeEnum>(pendingScreenSize_);
        ApplyUIMetrics();
    }
    sensitivity_ = pendingSensitivity_;
    ApplyTouchSensitivity(sensitivity_);
    UpdateAndSaveGameSettings(state_);
}

// Game::UpdateTimeOfDay @ 0x66a60 (ghidra)
// index = (int)((1 - sliderValue) * (count-1) + 0.5); label from TimesOfDay[index].
// Continuous analogue: dayFraction = 1 - v  (same (1-v) orientation as terrain size).
void Game::UpdateTimeOfDay() {
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        UIElement* s = p.doc.Find("time");
        if (!s) s = p.doc.Find("time_i");
        if (!s) s = p.doc.Find("time_of_day");
        if (!s || s->type != UIElement::Type::Slider) continue;
        float v = s->currentValue;
        if (v < 0.f) v = 0.f;
        if (v > 1.f) v = 1.f;
        // Binary: (1 - local_64) * …
        float day = 1.f - v;
        if (day < 0.f) day = 0.f;
        if (day > 1.f) day = 1.f;

        float hoursF = day * 24.f;
        int hours = (int)hoursF;
        if (hours >= 24) hours = 23;
        int mins = (int)((hoursF - (float)hours) * 60.f);
        if (mins > 59) mins = 59;
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%02d:%02d", hours, mins);
        if (UIElement* lab = p.doc.Find("time_v"))
            lab->text = buf;
        if (UIElement* lab = p.doc.Find("time_of_day_v"))
            lab->text = buf;

        if (timeSliderApplyClock_) {
            timeOfDay_ = day;
            const long long kDayMs = 1209600LL;
            long long target = (long long)(day * (double)kDayMs);
            if (target < 0) target = 0;
            if (target >= kDayMs) target = kDayMs - 1;
            long long phase = worldTimeMs_ % kDayMs;
            if (phase < 0) phase += kDayMs;
            worldTimeMs_ += (target - phase);
        }
    }
}

// Game::UpdateSensitivity @ 0x66be0
// Constants from binary data: 0.5, 40, 30, 10, 0.1, -1.0
// Formats: "1", "%.1f", "1 / %.1f" → sensitivity_v
void Game::UpdateSensitivity() {
    // Binary @ 0x66be0 / kiloblocks: 40 steps; store RAW s (>=1 or <=-1).
    // s == -1 → store 1.0 (label "1"). s < -1 means actual scale 1/|s|, kept negative in EXPG.
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        UIElement* s = p.doc.Find("sensitivity");
        if (!s) s = p.doc.Find("sensitivity_i");
        if (!s || s->type != UIElement::Type::Slider) continue;
        float v = s->currentValue;
        if (v < 0.f) v = 0.f;
        if (v > 1.f) v = 1.f;
        float step = (float)(int)(v * 40.f + 0.5f);
        float sens = (v >= 0.5f) ? (step - 10.f) * 0.1f : (step - 30.f) * 0.1f;
        char buf[32];
        if (sens == -1.f) {
            pendingSensitivity_ = 1.f;
            std::snprintf(buf, sizeof(buf), "1");
        } else if (sens > 1.f) {
            pendingSensitivity_ = sens;
            std::snprintf(buf, sizeof(buf), "%.1f", (double)sens);
        } else if (sens >= -1.f) {
            pendingSensitivity_ = 1.f;
            std::snprintf(buf, sizeof(buf), "1");
        } else {
            pendingSensitivity_ = sens; // negative EXPG form
            std::snprintf(buf, sizeof(buf), "1 / %.1f", (double)(-sens));
        }
        if (UIElement* lab = p.doc.Find("sensitivity_v"))
            lab->text = buf;
    }
}

// Game::UpdateSkyBox @ 0x62d10
// timeOfDay = (worldTimeMs % 0x127500) / period; SetTimeOfDay on sky;
// Clouds::SetSkyLightScale = 0.2 + 0.8 * dayFactor (1.0 day / 0.2 night).
void Game::UpdateSkyBox() {
    const long long kDayMs = 1209600LL; // 0x127500
    long long phase = worldTimeMs_ % kDayMs;
    if (phase < 0) phase += kDayMs;
    timeOfDay_ = (float)phase / (float)kDayMs;
    // dayFactor mirrored for clouds (SkyBox recomputes on SetTimeOfDay in GL frame)
    // Binary: fVar7 = 0.8 * dayFactor + 0.2
    // Applied to Clouds via GLApplication after SetTimeOfDay.
}

// Game::UpdateTime @ 0x62cb0 — accumulate ApplicationBase::Clock delta into
// this+0x40 (64-bit). Game::UpdateSkyBox @ 0x62d10 then:
//   SetTimeOfDay( (timeCounter % 0x127500) / 1209600.0f )
// Day period 0x127500 = 1209600 ms ≈ 20.16 min (binary constant).
void Game::UpdateTime() {
    using clock = std::chrono::steady_clock;
    static clock::time_point s_prev = clock::now();
    static bool s_init = false;
    auto now = clock::now();
    if (!s_init) {
        s_prev = now;
        s_init = true;
        return;
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - s_prev).count();
    s_prev = now;
    if (ms < 0) ms = 0;
    // Globals.MaxTimestep (start.scene); clamp spike after resume. 0 = no clamp.
    if (maxTimestepMs_ > 0 && ms > maxTimestepMs_) ms = maxTimestepMs_;
    // TimeMultiplier from Globals (default 1)
    float scale = timeMultiplier_;
    if (scale < 0.01f) scale = 0.01f;
    long long add = (long long)((float)ms * scale);
    worldTimeMs_ += add;
    // 0x127500 = 1209600
    const long long kDayMs = 1209600LL;
    long long phase = worldTimeMs_ % kDayMs;
    if (phase < 0) phase += kDayMs;
    timeOfDay_ = (float)phase / (float)kDayMs;
}

void Game::SelectPaletteItem(int index) {
    // Binary 0x651c0: dac = arg + db0; UpdatePaletteUI; EntityPlayerSet.SelectMaterial(dac)
    if (index < 0) index = 0;
    int pageBase = palettePage_ * 9; // db0 stored as page*9
    if (index <= 8)
        paletteItem_ = pageBase + index;
    else
        paletteItem_ = index;
    UpdatePaletteUI();
}

void Game::SelectPalettePage(int page, int) {
    // Binary / kiloblocks SelectPalettePage: change visible page (offset) ONLY.
    // Do NOT rewrite paletteItem_ to page*9+slot — that forced the same grid cell
    // on the new page to become the selected material after close, even when the
    // user only flipped pages and never tapped a block.
    int pageCount = 7; // menu_mtl_set_0..6 default
    int maxSel = grid_.MaxSelIndex();
    if (maxSel > 0) {
        pageCount = (maxSel + 8) / 9;
        if (pageCount < 1) pageCount = 1;
        if (pageCount > 32) pageCount = 32;
    }
    if (page == -2) palettePage_ += 1;
    else if (page == -1) palettePage_ -= 1;
    else if (page >= 0) palettePage_ = page;
    if (palettePage_ < 0) {
        palettePage_ = pageCount - 1;
        if (palettePage_ < 0) palettePage_ = 0;
    }
    if (palettePage_ >= pageCount) palettePage_ = 0;
    // paletteItem_ stays the last explicitly SelectPaletteItem material (absolute).
    // UpdatePaletteUI highlights a slot only if that item is on the current page.
    UpdatePaletteUI();
}

// Game::UpdatePaletteUI @ 0x74980
// Page tabs (menu_mtl_set_*): binary scrolls visible labels when pageCount > nTabs.
//   half = nTabs/2
//   if page < half:          label[i] = i+1,  selected iff i==page
//   else if page < total-half: label[i] = page+1-half+i, selected iff i==half
//   else:                    label[i] = total-nTabs+i+1, selected iff page==start+i
void Game::UpdatePaletteUI() {
    const int pageSize = 9;
    const int pageBase = palettePage_ * pageSize;
    const int selSlot = paletteItem_ - pageBase;

    int pageCount = 1;
    int maxSel = grid_.MaxSelIndex();
    if (maxSel > 0) {
        pageCount = (maxSel + pageSize - 1) / pageSize;
        if (pageCount < 1) pageCount = 1;
    }

    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        p.doc.SetPalettePage(palettePage_);

        // Collect page-tab elements in index order (menu_mtl_set_0 .. _N)
        std::vector<UIElement*> tabs;
        tabs.reserve(8);
        for (int i = 0; i < 16; ++i) {
            char name[32];
            std::snprintf(name, sizeof(name), "menu_mtl_set_%d", i);
            if (UIElement* e = p.doc.Find(name))
                tabs.push_back(e);
            else
                break;
        }
        const int nTabs = (int)tabs.size();
        if (nTabs > 0 && pageCount > 0) {
            const int half = nTabs / 2;
            int startLabel = 0; // 0-based page index shown on first tab
            if (palettePage_ < half || pageCount <= nTabs) {
                startLabel = 0;
            } else if (palettePage_ < pageCount - half) {
                startLabel = palettePage_ - half;
            } else {
                startLabel = pageCount - nTabs;
                if (startLabel < 0) startLabel = 0;
            }
            for (int i = 0; i < nTabs; ++i) {
                int pageIdx = startLabel + i;
                char buf[16];
                std::snprintf(buf, sizeof(buf), "%d", pageIdx + 1);
                if (tabs[i]->text != buf)
                    tabs[i]->text = buf;
                tabs[i]->selected = (pageIdx == palettePage_);
            }
        }

        for (auto& e : p.doc.All()) {
            if (e.name.compare(0, 9, "menu_mtl_") == 0 && e.name.size() == 10) {
                int slot = e.name[9] - '0';
                e.selected = (slot >= 0 && slot <= 8 && slot == selSlot
                              && paletteItem_ == pageBase + slot);
            }
            if (e.type == UIElement::Type::GridModelMtl) {
                int n = e.arrayWidth * e.arrayHeight;
                if (n < 1) n = 9;
                if ((int)e.materials.size() < n) e.materials.resize((size_t)n, 0);
                // Draw path: materials[i] = local slot; absolute = palettePage_*9+slot
                // (binary stores absolute db0+i; our Draw adds page base once).
                for (int i = 0; i < n; ++i)
                    e.materials[(size_t)i] = i;
            }
        }
    }
}

void Game::SelectNext() {
    // 3rd-party SelectNext — advance selectedGame_ with wrap disabled
    if (gameList_.empty()) return;
    if (gameListIndex_ + 1 < (int)gameList_.size()) {
        ++gameListIndex_;
        for (auto& p : uiPanels_) {
            if (!p.visible || !p.loaded) continue;
            if (p.sceneName.find("select_terrain") != std::string::npos)
                p.doc.ResolveAll((float)screenW_, (float)screenH_);
        }
        UpdateGameListUI();
        for (auto& p : uiPanels_) {
            if (!p.visible || !p.loaded) continue;
            if (p.sceneName.find("select_terrain") != std::string::npos)
                p.doc.ResolveAll((float)screenW_, (float)screenH_);
        }
    }
}

void Game::SelectPrev() {
    if (gameList_.empty()) return;
    if (gameListIndex_ > 0) {
        --gameListIndex_;
        for (auto& p : uiPanels_) {
            if (!p.visible || !p.loaded) continue;
            if (p.sceneName.find("select_terrain") != std::string::npos)
                p.doc.ResolveAll((float)screenW_, (float)screenH_);
        }
        UpdateGameListUI();
        for (auto& p : uiPanels_) {
            if (!p.visible || !p.loaded) continue;
            if (p.sceneName.find("select_terrain") != std::string::npos)
                p.doc.ResolveAll((float)screenW_, (float)screenH_);
        }
    }
}

void Game::FlyModeToggle() {
    SetFlying(!playerSet_.GetFlying());
}
void Game::SetFlying(bool on) {
    // Game::SetFlying @ 0x7b910 — EntityPlayerSet::SetFlying + SetText on fly_mode_toggle.
    // Binary (PIC): when param_1 true → string @ Walking; when false → Flying.
    // Button shows the mode you SWITCH TO, not the current mode.
    playerSet_.SetFlying(on);
    const char* key = on ? "/Walking/Walking" : "/Flying/Flying";
    std::string label = Localization::Instance().Localize(key);
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (UIElement* e = p.doc.Find("fly_mode_toggle"))
            e->text = label;
    }
}

void Game::ShowElement(UISceneObject* ui, const char* name, bool visible) {
    if (!ui) return;
    // match wildcard patterns like hud_* 
    if (name && ui->name.find(name) != std::string::npos)
        ui->visible = visible;
}
void Game::SetText(UISceneObject*, const char*, const char*) {}
void Game::SetValue(UISceneObject*, const char*, float) {}
bool Game::GetValue(UISceneObject*, const char*, float& out) { out = 0; return false; }
void Game::ShowMessage(const char* text, MessagePriority) {
    if (text) std::cout << "[MSG] " << text << std::endl;
}
void Game::UpdateScreenMessages() {}

// Binary SetFlying / SelectTerrainType / SelectScreenSize update element Text via Localize.
// Central refresh so labels stay correct without requiring a button press.
void Game::RefreshDynamicUILabels() {
    // fly_mode_toggle: show target mode (binary SetFlying string select)
    {
        bool flying = playerSet_.GetFlying();
        std::string fly = Localization::Instance().Localize(
            flying ? "/Walking/Walking" : "/Flying/Flying");
        for (auto& p : uiPanels_) {
            if (!p.loaded) continue;
            if (UIElement* e = p.doc.Find("fly_mode_toggle"))
                e->text = fly;
        }
    }
    // menu_full_version stays hidden (design Visible=0; wildcard menu_* SetVisible 1
    // must not re-show it over menu_select_terrain at the same position).
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (UIElement* e = p.doc.Find("menu_full_version"))
            e->visible = false;
    }
    // screen_size: "Screen: " + Phone|Small tablet|Tablet
    {
        const char* sizeKey = "/ScreenSizePhone/";
        switch (static_cast<ScreenSizeEnum>(pendingScreenSize_)) {
            case ScreenSizeEnum::SmallTablet: sizeKey = "/ScreenSizeSmallTablet/"; break;
            case ScreenSizeEnum::Tablet: sizeKey = "/ScreenSizeTablet/"; break;
            default: break;
        }
        // also respect applied enum if pending matches
        ScreenSizeEnum se = screenSizeEnum_;
        if ((int)pendingScreenSize_ >= 0)
            se = static_cast<ScreenSizeEnum>(pendingScreenSize_);
        switch (se) {
            case ScreenSizeEnum::SmallTablet: sizeKey = "/ScreenSizeSmallTablet/"; break;
            case ScreenSizeEnum::Tablet: sizeKey = "/ScreenSizeTablet/"; break;
            default: sizeKey = "/ScreenSizePhone/"; break;
        }
        std::string head = Localization::Instance().Localize("/ScreenSize/Screen: ");
        std::string val = Localization::Instance().Localize(sizeKey);
        // Localize of key-only may return empty — fall back to English stems
        if (val.empty() || val[0] == '/') {
            if (se == ScreenSizeEnum::SmallTablet) val = "Small tablet";
            else if (se == ScreenSizeEnum::Tablet) val = "Tablet";
            else val = "Smartphone";
        }
        std::string full = head + val;
        for (auto& p : uiPanels_) {
            if (!p.loaded) continue;
            if (UIElement* e = p.doc.Find("screen_size"))
                e->text = full;
        }
    }
    // terrain_type: "Terrain Type: " + Test|Flat|Earth|Shore
    {
        const char* typeKey = "/TerrainTypeEarth/Earth";
        switch (terrainType_) {
            case TerrainType::Flat: typeKey = "/TerrainTypeFlat/Flat"; break;
            case TerrainType::Test: typeKey = "/TerrainTypeTest/Test"; break;
            case TerrainType::Shore: typeKey = "/TerrainTypeShore/Shore"; break;
            case TerrainType::Earth: typeKey = "/TerrainTypeEarth/Earth"; break;
            default: break;
        }
        std::string head = Localization::Instance().Localize("/TerrainType/Terrain Type: ");
        std::string val = Localization::Instance().Localize(typeKey);
        if (val.empty() || val[0] == '/') {
            if (terrainType_ == TerrainType::Flat) val = "Flat";
            else if (terrainType_ == TerrainType::Test) val = "Test";
            else if (terrainType_ == TerrainType::Shore) val = "Shore";
            else val = "Earth";
        }
        std::string full = head + val;
        for (auto& p : uiPanels_) {
            if (!p.loaded) continue;
            if (UIElement* e = p.doc.Find("terrain_type"))
                e->text = full;
        }
    }
}

void Game::UpdateHUDUI() {
    // Sync UIElement::pressed / selected from input + palette + options state.
    // Binary CheckElementState / state styles: State[0] default/pressed, State[1] selected.
    RefreshDynamicUILabels();

    // --- HUD: pressed from held discrete buttons ---
    UIDocument& hudDoc = GetHud();
    if (hudLoaded_ && !menuOpen_) {
        static const char* kHudBtns[] = {
            "hud_up", "hud_down", "hud_left", "hud_right",
            "hud_jump", "hud_delete", "hud_add", "hud_activate", "hud_menu"
        };
        for (const char* n : kHudBtns) {
            if (UIElement* e = hudDoc.Find(n))
                e->pressed = input_.IsHudButtonHeld(n);
        }
    } else if (hudLoaded_) {
        for (auto& e : hudDoc.All()) e.pressed = false;
    }

    // Game::UpdateHUDUI @ 0x74860 — hud_activate only when looking-cell index ≥0 and
    // GridData::IsActiveCell(cell). Design Visible=0; default stays hidden.
    if (hudLoaded_) {
        if (UIElement* act = hudDoc.Find("hud_activate")) {
            bool show = false;
            if (!menuOpen_ && player_) {
                Vector eye = player_->GetEyePosition();
                Vector dir = player_->GetLookDirection();
                float reach = player_->GetOperationDistance();
                Vector to(eye.x + dir.x * reach, eye.y + dir.y * reach, eye.z + dir.z * reach);
                GridDataTraceResult tr{};
                grid_.TracePoint(eye, to, tr, player_);
                if (tr.hit)
                    show = grid_.IsActiveCellType(tr.blockType);
            }
            act->visible = show;
            if (!show)
                act->pressed = false;
        }
    }

    // Palette selected + GridModelMtl page materials (binary UpdatePaletteUI)
    UpdatePaletteUI();

    // Walk every loaded panel (menu, graphics, terrain, …)
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        for (auto& e : p.doc.All()) {
            // Preserve in-progress drag/press on slider thumbs
            if (e.isDragging)
                continue;

            // Terrain type radio buttons (new_terrain panel)
            if (e.name == "terrain_earth" || e.name == "earth")
                e.selected = (terrainType_ == TerrainType::Earth);
            else if (e.name == "terrain_flat" || e.name == "flat")
                e.selected = (terrainType_ == TerrainType::Flat);
            else if (e.name == "terrain_test" || e.name == "test")
                e.selected = (terrainType_ == TerrainType::Test);
        }

        // Graphics option display text (mirrors Select* pending labels).
        // MUST use the same loc keys as SelectDrawDistance/SelectLeavesQuality/…
        // — this runs every UpdateHUDUI frame and previously overwrote Select*
        // with English "Far"/"Fancy"/"On" literals after the localized prefix.
        if (p.sceneName.find("graphics") != std::string::npos) {
            auto setText = [&](const char* name, const std::string& t) {
                if (UIElement* e = p.doc.Find(name)) e->text = t;
            };
            auto& loc = Localization::Instance();
            static const char* kDistKey[] = {
                "/DrawDistanceTiny/Tiny", "/DrawDistanceShort/Short",
                "/DrawDistanceNormal/Normal", "/DrawDistanceFar/Far"
            };
            int dd = (int)drawDistancePending_;
            if (dd < 0) dd = 0; if (dd > 3) dd = 3;
            setText("draw_distance",
                    loc.Localize("/DrawDistance/Draw Distance: ") + loc.Localize(kDistKey[dd]));
            static const char* kLeavesKey[] = {
                "/HighPerformance/Off", "/Performance/Fast", "/Quality/Fancy"
            };
            int lq = (int)leavesQualityPending_;
            if (lq < 0) lq = 0; if (lq > 2) lq = 2;
            setText("leaves_quality",
                    loc.Localize("/LeavesQuality/Leaves: ") + loc.Localize(kLeavesKey[lq]));
            setText("clouds",
                    loc.Localize("/Clouds/Clouds: ") +
                    loc.Localize(cloudsPending_ ? "/CloudsOn/On" : "/CloudsOff/Off"));
            setText("animated_water",
                    loc.Localize("/AnimatedWater/Animated water: ") +
                    loc.Localize(animatedWaterPending_ ? "/AnimatedWaterOn/On"
                                                       : "/AnimatedWaterOff/Off"));
        }
    }
}

// GLApplication::SetUINeedFastResponse @ 0x6ff50 (16 B) — flag for tight UI frame
void Game::SetUINeedFastResponse() {
    // Original sets a one-shot fast-response flag on GL app; no local state yet
}

// Scene::FinishScreenshot @ 0xd3e20 (16 B) — completes async screenshot capture
void Game::FinishScreenshot() {
    // Scene messages: open Select Terrain / New Terrain.
    // Persist any completed capture; if still Playing, request one more from the 3D view.
    if (screenshotValid_)
        SaveScreenshot();
    if (state_ == GameState::Playing)
        RequestScreenshotCapture();
}

void Game::RequestScreenshotCapture() {
    // Binary Pause path: mark pending while still Playing so next Frame captures 3D FBO
    if (state_ != GameState::Playing) return;
    // save%02d supports 00..99 (kNumSaveSlots); old >9 check blocked most slots
    if (activeSaveSlot_ < 0 || activeSaveSlot_ >= kNumSaveSlots) return;
    screenshotWidth_ = 330;
    screenshotHeight_ = 198;
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (p.sceneName.find("select_terrain") == std::string::npos) continue;
        if (UIElement* e = p.doc.Find("screenshot")) {
            int w = (int)(e->sizeW + 0.5f);
            int h = (int)(e->sizeH + 0.5f);
            if (w >= 8 && h >= 8) {
                screenshotWidth_ = w;
                screenshotHeight_ = h;
            }
            break;
        }
    }
    screenshotSlot_ = activeSaveSlot_;
    screenshotPending_ = true;
    screenshotBlackRetries_ = 0;
    GAME_LOGI("Screenshot pending slot=%d size=%dx%d", screenshotSlot_,
              screenshotWidth_, screenshotHeight_);
}

void Game::CaptureScreenshotIfPending(int screenW, int screenH) {
    // After RenderWorld, before HUD — glReadPixels + box-filter downscale → save%02d.dds
    if (!screenshotPending_) return;
    int slot = screenshotSlot_;
    if (slot < 0 || slot >= kNumSaveSlots) slot = activeSaveSlot_;
#if !defined(__ANDROID__) && !defined(ANDROID)
    (void)screenW; (void)screenH; (void)slot;
    screenshotPending_ = false;
    return;
#else
    // Keep pending until success — transient 0-size / black frames must not drop the request.
    if (screenW <= 0 || screenH <= 0 || screenshotWidth_ <= 0 || screenshotHeight_ <= 0)
        return;
    if (slot < 0 || slot >= kNumSaveSlots) {
        screenshotPending_ = false;
        return;
    }

    // Ensure all pending draws hit the default framebuffer before readback.
    glFlush();
    glFinish();
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    std::vector<unsigned char> pixels((size_t)screenW * (size_t)screenH * 4, 0);
    glReadPixels(0, 0, screenW, screenH, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

    unsigned long long sum = 0;
    const size_t sampleN = (size_t)screenW * (size_t)screenH;
    for (size_t i = 0; i < sampleN; i += 16) {
        const unsigned char* p = &pixels[i * 4];
        sum += (unsigned)p[0] + p[1] + p[2];
    }
    if (sum == 0) {
        ++screenshotBlackRetries_;
        // Few retries only — never spin glReadPixels for dozens of frames in-game
        if (screenshotBlackRetries_ < 3)
            return;
        screenshotPending_ = false;
        screenshotBlackRetries_ = 0;
        GAME_LOGE("Screenshot aborted (black) slot=%d — DDS not written", slot);
        return;
    }
    screenshotBlackRetries_ = 0;
    screenshotPending_ = false;

    screenshot_.width = screenshotWidth_;
    screenshot_.height = screenshotHeight_;
    screenshot_.pixels.assign((size_t)screenshotWidth_ * (size_t)screenshotHeight_, 0);
    const float aspect = (float)screenshotWidth_ / (float)screenshotHeight_;
    int cw = screenW, ch = (int)(screenW / aspect);
    if (ch > screenH) {
        ch = screenH;
        cw = (int)(screenH * aspect);
    }
    const int ox = (screenW - cw) / 2;
    const int oy = (screenH - ch) / 2;
    for (int y = 0; y < screenshotHeight_; ++y) {
        int sy0 = oy + y * ch / screenshotHeight_;
        int sy1 = oy + (y + 1) * ch / screenshotHeight_;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < screenshotWidth_; ++x) {
            int sx0 = ox + x * cw / screenshotWidth_;
            int sx1 = ox + (x + 1) * cw / screenshotWidth_;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (int sy = sy0; sy < sy1 && sy < screenH; ++sy) {
                for (int sx = sx0; sx < sx1 && sx < screenW; ++sx) {
                    const unsigned char* p =
                        &pixels[((size_t)(screenH - 1 - sy) * (size_t)screenW + (size_t)sx) * 4];
                    r += p[0]; g += p[1]; b += p[2];
                    ++n;
                }
            }
            if (!n) n = 1;
            screenshot_.pixels[(size_t)y * (size_t)screenshotWidth_ + (size_t)x] =
                0xff000000u | ((r / n) << 16) | ((g / n) << 8) | (b / n);
        }
    }
    screenshotSlot_ = slot;
    screenshotValid_ = true;
    // kiloblocks writes on Stop; we also write immediately so the file exists
    // even if the user never hits Select Terrain.
    char path[512];
    GetSaveName(path, "save%02d.dds", slot);
    if (SaveDDS(path, screenshot_))
        GAME_LOGI("SaveScreenshot → %s (%dx%d) slot=%d", path,
                  screenshot_.width, screenshot_.height, slot);
    else
        GAME_LOGE("SaveScreenshot FAILED → %s (files=%s)", path, Assets::FilesPath());
#endif
}


void Game::ShowProgressScreen(const char* msg) { ShowMessage(msg, MessagePriority::Normal); }
void Game::HideProgressScreen() {}

// Game::EnterGameSettings @ 0x66e20 (ghidra)
// GetTimesOfDay → SetValue("time", 1 - index/(n-1)) → UpdateTimeOfDay (label only).
// Continuous: sliderValue = 1 - timeOfDay_ so thumb matches binary orientation.
void Game::EnterGameSettings() {
    float day = timeOfDay_;
    if (day < 0.f) day = 0.f;
    if (day > 1.f) day = 1.f;
    float v = 1.f - day; // binary SetValue(1 - index/(n-1))
    if (v < 0.f) v = 0.f;
    if (v > 1.f) v = 1.f;
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (p.sceneName.find("game_options") == std::string::npos) continue;
        for (const char* n : {"time", "time_i", "time_of_day"}) {
            if (UIElement* s = p.doc.Find(n)) {
                s->currentValue = v;
            }
        }
        p.doc.LayoutSliders();
    }
    timeSliderApplyClock_ = false;
    UpdateTimeOfDay();
}

// Game::EnterControlsSettings @ 0x66f00 — push sensitivity into controls UI
void Game::EnterControlsSettings() {
    // Binary: slider from stored EXPG form (kiloblocks EnterControlsSettings).
    pendingSensitivity_ = sensitivity_;
    float s = sensitivity_;
    float value;
    if (s >= 1.f)
        value = (s - 1.f) * 0.25f + 0.5f;
    else
        value = (s - 3.f) * 0.25f + 1.5f;
    if (value < 0.f) value = 0.f;
    if (value > 1.f) value = 1.f;
    for (auto& p : uiPanels_) {
        if (!p.loaded) continue;
        if (UIElement* el = p.doc.Find("sensitivity")) {
            if (el->type == UIElement::Type::Slider)
                el->currentValue = value;
        }
        if (UIElement* el = p.doc.Find("sensitivity_i")) {
            if (el->type == UIElement::Type::Slider)
                el->currentValue = value;
        }
    }
    UpdateSensitivity();
}

// Game::EnterGraphicsSettings @ 0x64130
void Game::EnterGraphicsSettings() {
    // 0x64130: Select*(applied fields +0x84/+0x88/+0x8c/+0x8d) → fills pending + UI
    SelectDrawDistance(drawDistance_);
    SelectLeavesQuality(leavesQualityApplied_);
    SelectClouds(cloudsEnabled_);
    SelectAnimatedWater(animatedWater_);
}

// EnterControlsSettings already defined above with slider push; ensure pending mirrors applied.

// Game::OnScreenClicked @ 0x69ce0 — progress screen dismiss
void Game::ScreenClicked() {
    HideProgressScreen();
}

// Game::Copy @ 0x6a900 / Delete @ 0x6b3c0 — save slot ops (bodies large; structure only)
void Game::Copy() {
    // Binary copies save files for current gameListIndex_
}

void Game::Delete() {
    // Binary deletes save at gameListIndex_, refreshes list via EnterGameList scan
    if (gameListCount_ > 0 && gameListIndex_ >= 0 && gameListIndex_ < gameListCount_) {
        int slot = gameListSlots_[(size_t)gameListIndex_];
        RemoveSaveFiles(slot);
        char path[512];
        GetSaveName(path, "world_%d.elw", slot);
        std::remove(path);
        EnterGameList(); // rescan + UpdateGameListUI
    }
}

// --- Message dispatcher ---
void Game::ParseAndRunCommand(const std::string& cmd) {
    std::string s = cmd;
    // trim
    auto a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return;
    s = s.substr(a);

    if (s == "ClearInput") return;

    // "Game Call MethodName"
    if (s.compare(0, 10, "Game Call ") == 0) {
        std::string method = s.substr(10);
        if (method == "UpdateDrawDistance") UpdateDrawDistance();
        else if (method == "UpdateLeavesQuality") UpdateLeavesQuality();
        else if (method == "UpdateClouds") UpdateClouds();
        else if (method == "UpdateAnimatedWater") UpdateAnimatedWater();
        else if (method == "ApplyGraphicsSettings") ApplyGraphicsSettings();
        else if (method == "ApplyGameSettings") ApplyGameSettings();
        else if (method == "UpdateTimeOfDay") UpdateTimeOfDay();
        else if (method == "UpdateSensitivity") UpdateSensitivity();
        else if (method == "UpdateTerrainType") UpdateTerrainType();
        else if (method == "UpdateTerrainSize") UpdateTerrainSize();
        else if (method == "SetUINeedFastResponse") SetUINeedFastResponse();
        else if (method == "FinishScreenshot") FinishScreenshot();
        else if (method == "EnterGameList") EnterGameList();
        else if (method == "LeaveGameList") LeaveGameList();
        else if (method == "EnterGameSettings") EnterGameSettings();
        else if (method == "EnterControlsSettings") EnterControlsSettings();
        else if (method == "EnterGraphicsSettings") EnterGraphicsSettings();
        else if (method == "FlyModeToggle") FlyModeToggle();
        else if (method == "ApplyControlsSettings") ApplyControlsSettings();
        else if (method == "UpdateScreenSize") {
            // Game::SelectScreenSize path — cycle pendingScreenSize_
            {
            ScreenSizeEnum allowed[3];
            int n = GameUIMetrics::GetAllowed(screenW_, screenH_, allowed);
            if (n < 1) n = 1;
            int idx = 0;
            for (int i = 0; i < n; ++i)
                if ((int)allowed[i] == (int)screenSizeEnum_) { idx = i; break; }
            idx = (idx + 1) % n;
            SelectScreenSize(allowed[idx]);
            pendingScreenSize_ = (int)allowed[idx];
        }
        }
        else if (method == "ScreenClicked") ScreenClicked();
        else if (method == "UpdateSkyBox") UpdateSkyBox();
        else {
            // unknown Game Call
        }
        return;
    }

    // "Game SelectPaletteItem N"
    if (s.compare(0, 23, "Game SelectPaletteItem ") == 0) {
        int idx = std::atoi(s.c_str() + 23);
        SelectPaletteItem(idx);
        return;
    }

    // "Game SelectPalettePage N" or "Game SelectPalettePage N M"
    if (s.compare(0, 23, "Game SelectPalettePage ") == 0) {
        int page = 0, arg = 0;
        std::sscanf(s.c_str() + 23, "%d %d", &page, &arg);
        SelectPalettePage(page, arg);
        return;
    }

    // "Game CreateElement"
    if (s == "Game CreateElement") {
        CreateElement();
        return;
    }

    // "Game Play" — 3rd-party: Play(gameList_[selected].slot)
    if (s == "Game Play") {
        int slot = 0;
        if (!gameList_.empty() && gameListIndex_ >= 0 &&
            gameListIndex_ < (int)gameList_.size())
            slot = gameList_[(size_t)gameListIndex_].slot;
        else if (gameListCount_ > 0 && gameListIndex_ >= 0 &&
                 gameListIndex_ < gameListCount_)
            slot = gameListSlots_[(size_t)gameListIndex_];
        forceWorldSelect_ = false;
        Play(slot);
        // Close list panels into HUD (DSL also sets visibility; ensure state)
        if (state_ == GameState::Playing) {
            SetPanelVisiblePattern("select_terrain_*", false);
            SetPanelVisiblePattern("terrain_info_*", false);
            SetPanelVisiblePattern("menu_*", false);
            SetPanelVisiblePattern("hud_*", true);
            menuOpen_ = false;
        }
        return;
    }

    // "Game Call EnterGraphicsSettings" already covered; extra Game Calls from scene
    if (s.compare(0, 10, "Game Call ") == 0) {
        // already handled above
        return;
    }
    if (s == "Game CopyElement") { Copy(); return; }
    if (s == "Game DeleteElement") { Delete(); return; }
    // "Game SelectElement 0|1" — prefix length is 19 ("Game SelectElement ")
    if (s.compare(0, 19, "Game SelectElement ") == 0) {
        int dir = std::atoi(s.c_str() + 19);
        if (dir == 0) SelectPrev();
        else SelectNext();
        return;
    }
    // Tolerate missing trailing space / alternate forms
    if (s.compare(0, 18, "Game SelectElement") == 0) {
        const char* p = s.c_str() + 18;
        while (*p == ' ') ++p;
        int dir = std::atoi(p);
        if (dir == 0) SelectPrev();
        else SelectNext();
        return;
    }

    // Visibility: "hud_* SetVisible 0" / "options_* SetVisible 1"
    // Original targets UISceneObject names (menu_ui, options_ui, …), not only elements.
    auto pos = s.find(" SetVisible ");
    if (pos != std::string::npos) {
        std::string pattern = s.substr(0, pos);
        bool vis = (s.find(" SetVisible 1") != std::string::npos);
        SetPanelVisiblePattern(pattern, vis);
        return;
    }
}

void Game::DispatchMessage(const std::string& msg) {
    // Format from assets: "element_selector;cmd1;cmd2;..."
    // First segment is the UI element name that triggered the message; remaining are commands.
    std::stringstream ss(msg);
    std::string part;
    bool first = true;
    while (std::getline(ss, part, ';')) {
        if (first) { first = false; continue; }
        ParseAndRunCommand(part);
    }
}

void Game::DispatchMessageList(const std::vector<std::string>& msgs) {
    for (auto& m : msgs) DispatchMessage(m);
}

#include "Stream.h"
#include <cstdarg>
#include <cstdio>
#include <ctime>

void Game::GetSaveName(char* out, const char* fmt, ...) {
    // Binary @ 0x65590 — files dir + formatted name (Home/… → internalDataPath)
    if (!out) return;
    char name[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(name, sizeof(name), fmt ? fmt : "save%02d.dat", ap);
    va_end(ap);
    std::string full = Assets::ResolveWritePath(name);
    std::snprintf(out, 512, "%s", full.c_str());
}

void Game::RemoveSaveFiles(int slot) {
    char name[512];
    GetSaveName(name, "save%02d.dat", slot);
    std::remove(name);
    GetSaveName(name, "save%02d.dat-journal", slot);
    std::remove(name);
    GetSaveName(name, "save%02d.dds", slot);
    std::remove(name);
    // Original has no header_*.dat — EXPS is inside save%02d.dat
}

void Game::SaveGameHeader(GameHeader& hdr, Stream& stream) {
    int version = GameHeader::kVersion;
    hdr.magic = GameHeader::kMagic;
    hdr.reserved = 0;
    hdr.version = version;
    stream.Ser(hdr.magic);
    stream.Ser(hdr.reserved);
    stream.Ser(version);
    stream.Ser(hdr.creationTime);
    stream.Ser(hdr.modificationTime);
    stream.Ser(hdr.sizeY);
    stream.Ser(hdr.minX);
    stream.Ser(hdr.minZ);
    stream.Ser(hdr.maxX);
    stream.Ser(hdr.maxZ);
    stream.Ser(hdr.terrainType);
    stream.Ser(hdr.groundLevel);
    stream.Ser(hdr.flyingBlocks);
    stream.Ser(hdr.seed);
    stream.Ser(hdr.timeOfDay);
    stream.Ser(hdr.timeShift);
    stream.Ser(hdr.position[0]);
    stream.Ser(hdr.position[1]);
    stream.Ser(hdr.position[2]);
    stream.Ser(hdr.xRotation);
    stream.Ser(hdr.yRotation);
    stream.Ser(hdr.flags);
    stream.Ser(hdr.cloudsOffset[0]);
    stream.Ser(hdr.cloudsOffset[1]);
}

void Game::LoadGameHeader(GameHeader& hdr, Stream& stream) {
    hdr = GameHeader();
    stream.Ser(hdr.magic);
    stream.Ser(hdr.reserved);
    stream.Ser(hdr.version);
    if (hdr.magic != GameHeader::kMagic) return;
    stream.Ser(hdr.creationTime);
    stream.Ser(hdr.modificationTime);
    stream.Ser(hdr.sizeY);
    stream.Ser(hdr.minX);
    stream.Ser(hdr.minZ);
    stream.Ser(hdr.maxX);
    stream.Ser(hdr.maxZ);
    stream.Ser(hdr.terrainType);
    stream.Ser(hdr.groundLevel);
    stream.Ser(hdr.flyingBlocks);
    stream.Ser(hdr.seed);
    stream.Ser(hdr.timeOfDay);
    stream.Ser(hdr.timeShift);
    stream.Ser(hdr.position[0]);
    stream.Ser(hdr.position[1]);
    stream.Ser(hdr.position[2]);
    stream.Ser(hdr.xRotation);
    stream.Ser(hdr.yRotation);
    stream.Ser(hdr.flags);
    stream.Ser(hdr.cloudsOffset[0]);
    stream.Ser(hdr.cloudsOffset[1]);
}

void Game::SaveGameSettings(GameSettings& settings, Stream& stream) {
    settings.magic = GameSettings::kMagic;
    settings.reserved = 0;
    settings.version = GameSettings::kVersion;
    stream.Ser(settings.magic);
    stream.Ser(settings.reserved);
    stream.Ser(settings.version);
    stream.Ser(settings.currentGame);
    stream.Ser(settings.gameState);
    stream.Ser(settings.drawDistance);
    stream.Ser(settings.leavesQuality);
    stream.Ser(settings.clouds);
    stream.Ser(settings.animatedWater);
    stream.Ser(settings.screenSize);
    stream.Ser(settings.sensitivity);
}

void Game::LoadGameSettings(GameSettings& settings, Stream& stream) {
    stream.Ser(settings.magic);
    stream.Ser(settings.reserved);
    stream.Ser(settings.version);
    stream.Ser(settings.currentGame);
    stream.Ser(settings.gameState);
    stream.Ser(settings.drawDistance);
    stream.Ser(settings.leavesQuality);
    stream.Ser(settings.clouds);
    stream.Ser(settings.animatedWater);
    stream.Ser(settings.screenSize);
    stream.Ser(settings.sensitivity);
}

void Game::StampActiveWorldIdentity() {
    activeWorldTerrainType_ = terrainType_;
    activeWorldGroundLevel_ = (terrainType_ == TerrainType::Flat) ? flatGroundLevel_
                            : (terrainType_ == TerrainType::Test) ? testGroundLevel_ : 0.5f;
    if (activeWorldGroundLevel_ < 0.f) activeWorldGroundLevel_ = 0.f;
    if (activeWorldGroundLevel_ > 1.f) activeWorldGroundLevel_ = 1.f;
    activeWorldFlyingBlocks_ = (terrainType_ == TerrainType::Test) ? testFlyingBlocks_ : 0.f;
    if (activeWorldFlyingBlocks_ < 0.f) activeWorldFlyingBlocks_ = 0.f;
    if (activeWorldFlyingBlocks_ > 1.f) activeWorldFlyingBlocks_ = 1.f;
    activeWorldSeed_ = worldSeed_;
    activeWorldIdentityValid_ = true;
}

void Game::RestoreActiveWorldUiIdentity() {
    if (!activeWorldIdentityValid_) return;
    // UI selection only — generators stay Init'd from Play/Stamp; stream uses
    // activeWorldTerrainType_ in GenerateColumnRange while Playing.
    terrainType_ = activeWorldTerrainType_;
    worldSeed_ = activeWorldSeed_;
    flatGroundLevel_ = activeWorldGroundLevel_;
    testGroundLevel_ = activeWorldGroundLevel_;
    testFlyingBlocks_ = activeWorldFlyingBlocks_;
}

void Game::UpdateAndSaveGameHeader() {

    // EXPS only inside save%02d.dat StorageFile header object — never a separate file.
    StorageFile* st = grid_.GetStorage();
    if (!st || !st->IsOpen()) return;
    GameHeader& hdr = header_;
    hdr.magic = GameHeader::kMagic;
    hdr.version = GameHeader::kVersion;
    if (hdr.creationTime == 0)
        hdr.creationTime = (int)std::time(nullptr);
    hdr.modificationTime = (int)std::time(nullptr);
    // EXPS min/max/sizeY must describe the LOGICAL world, never the resident
    // draw-distance window. For small worlds (e.g. 128) with Far DD (192)
    // streamingWorld_ is false — the old branch wrote origin+sizeX and inflated
    // 128×128×128 saves to 192×128×192, which then triggered out-of-bounds
    // generation and "chunks outside the world" after world switches.
    {
        const int lminX = grid_.LogicalMinX();
        const int lminZ = grid_.LogicalMinZ();
        const int lmaxX = grid_.LogicalMaxX();
        const int lmaxZ = grid_.LogicalMaxZ();
        const int lminY = grid_.LogicalMinY();
        const int lmaxY = grid_.LogicalMaxY();
        if (lmaxX > lminX && lmaxZ > lminZ) {
            hdr.minX = lminX;
            hdr.minZ = lminZ;
            hdr.maxX = lmaxX;
            hdr.maxZ = lmaxZ;
            const int sy = lmaxY - lminY;
            hdr.sizeY = (sy > 0) ? sy : (grid_.sizeY > 0 ? grid_.sizeY : 128);
        } else {
            // Brand-new / not yet bounded: fall back to resident box.
            hdr.minX = grid_.originX;
            hdr.minZ = grid_.originZ;
            hdr.maxX = grid_.originX + grid_.sizeX;
            hdr.maxZ = grid_.originZ + grid_.sizeZ;
            hdr.sizeY = grid_.sizeY > 0 ? grid_.sizeY : 128;
        }
    }
    // While Playing, EXPS identity must stay that of the *open* world — not the
    // new_terrain UI (SelectTerrainType changes terrainType_ for Create only).
    if (state_ == GameState::Playing && activeWorldIdentityValid_ && !forceNewWorld_) {
        hdr.terrainType = (int)activeWorldTerrainType_;
        hdr.groundLevel = activeWorldGroundLevel_;
        hdr.flyingBlocks = activeWorldFlyingBlocks_;
        hdr.seed = (uint64_t)activeWorldSeed_;
    } else {
        hdr.terrainType = (int)terrainType_;
        if (terrainType_ == TerrainType::Flat)
            hdr.groundLevel = flatGroundLevel_;
        else if (terrainType_ == TerrainType::Test)
            hdr.groundLevel = testGroundLevel_;
        else
            hdr.groundLevel = 0.5f;
        if (hdr.groundLevel < 0.f) hdr.groundLevel = 0.f;
        if (hdr.groundLevel > 1.f) hdr.groundLevel = 1.f;
        hdr.flyingBlocks = (terrainType_ == TerrainType::Test) ? testFlyingBlocks_ : 0.f;
        if (hdr.flyingBlocks < 0.f) hdr.flyingBlocks = 0.f;
        if (hdr.flyingBlocks > 1.f) hdr.flyingBlocks = 1.f;
        hdr.seed = (uint64_t)worldSeed_;
    }
    hdr.timeOfDay = worldTimeMs_;
    hdr.timeShift = worldTimeMs_;
    if (player_) {
        const Vector& sp = player_->GetPosition();
        // EXPS / binary: position is eye-origin (LocalBBox around eye).
        // EntityPlayer stores feet — write eye Y so original loads the same stand.
        hdr.position[0] = sp.x;
        hdr.position[1] = sp.y + player_->GetEyeHeight();
        hdr.position[2] = sp.z;
        // Binary: xRotation = pitch, yRotation = yaw
        hdr.xRotation = player_->GetPitch();
        hdr.yRotation = player_->GetYaw();
        if (playerSet_.GetFlying())
            hdr.flags |= 1;
        else
            hdr.flags &= ~1;
    }
    std::vector<uint8_t> blob;
    MemStream ms(blob, true);
    SaveGameHeader(hdr, ms);
    if (!st->BeginTransaction()) return;
    if (!st->SetHeaderObject(blob.data(), (int)blob.size())) {
        st->CancelTransaction();
        return;
    }
    st->CommitTransaction();
    headerLoaded_ = true;
}

void Game::UpdateAndSaveGameSettings(GameState st) {
    GameSettings s;
    s.drawDistance = (int)drawDistance_;
    if (s.drawDistance < 0) s.drawDistance = 0;
    if (s.drawDistance > 3) s.drawDistance = 3;
    s.leavesQuality = (int)leavesQualityApplied_;
    if (s.leavesQuality < 0) s.leavesQuality = 0;
    if (s.leavesQuality > 2) s.leavesQuality = 2;
    s.clouds = cloudsEnabled_ ? 1 : 0;
    s.animatedWater = animatedWater_ ? 1 : 0;
    s.screenSize = (int)screenSizeEnum_;
    if (s.screenSize < 0) s.screenSize = 0;
    if (s.screenSize > 2) s.screenSize = 2;
    s.sensitivity = sensitivity_;
    // Binary: 100 = no current game; only write real slot while Playing
    s.currentGame = (st == GameState::Playing && activeSaveSlot_ >= 0 && activeSaveSlot_ < 64)
                        ? activeSaveSlot_ : 100;
    s.gameState = (st == GameState::Playing) ? 1 : 0;
    char path[512];
    GetSaveName(path, "game.dat");
    FileStream fs;
    if (fs.Open(path, FileStream::Mode::Write)) {
        SaveGameSettings(s, fs);
        GAME_LOGI("Wrote game.dat → %s current=%d", path, s.currentGame);
    } else {
        GAME_LOGE("FAILED write game.dat → %s", path);
    }
}

void Game::SaveScreenshot() {
    // Binary Game::SaveScreenshot @ 0x7c4a0 — DDSFile::Save(save%02d.dds)
    if (!screenshotValid_) return;
    if (screenshot_.width <= 0 || screenshot_.height <= 0 || screenshot_.pixels.empty())
        return;
    int slot = screenshotSlot_;
    if (slot < 0 || slot >= kNumSaveSlots) slot = activeSaveSlot_;
    if (slot < 0 || slot >= kNumSaveSlots) return;
    char path[512];
    GetSaveName(path, "save%02d.dds", slot);
    if (SaveDDS(path, screenshot_))
        GAME_LOGI("SaveScreenshot → %s (%dx%d) slot=%d", path,
                  screenshot_.width, screenshot_.height, slot);
    else
        GAME_LOGE("SaveScreenshot FAILED → %s files=%s", path, Assets::FilesPath());
}

void Game::SetAnimatedWater(bool on) {
    fluidAnim.enabled = on;
}

void Game::TryBreakBlock() {
    if (!player_) return;
    // Queues mode 1; SetCell in FixedUpdate
    player_->AddOrDeleteBlock(true, 0, false);
}

void Game::TryPlaceBlock(unsigned char blockType) {
    if (!player_) return;
    // Queues mode 1 or 2; SetCell in FixedUpdate / FixedPostUpdate
    player_->AddOrDeleteBlock(false, blockType, false);
}

// Binary: EntityPlayerSet flag +0x264 → mode 3 → ActivateCell in FixedUpdate
void Game::TryActivateBlock() {
    if (!player_) return;
    player_->AddOrDeleteBlock(false, 0, true);
}

// Palette selection index is S-Index (blocks.txt column) stored in Material+0x20.
// Binary path: SelectPaletteItem → EntityPlayerSet.SelectMaterial → MtlSelIndexToCell.
// menu_mtl_N selects absolute palette slot; page offsets handled by SelectPalettePage.
unsigned char Game::GetSelectedBlockType() const {
    // Combined index: page base + item (SelectPaletteItem adds page base at +0xdac)
    int sel = paletteItem_;
    if (sel < 0) sel = 0;
    unsigned char cell = grid_.MtlSelIndexToCell(sel);
    if (cell != 0) return cell;
    // Fallback: if materials not loaded or S-Index -1 (air/water headers), place stone
    return 1;
}

void Game::GenerateColumnRange(GridData& g, int x0, int z0, int x1, int z1, int slot) {
    (void)slot;
    // On-demand columns for an *open* world must follow that world's EXPS identity.
    // new_terrain UI calls SelectTerrainType → mutates terrainType_ only for Create.
    // Using terrainType_ here mixed generators into existing saves when the player
    // opened New Terrain, changed type, cancelled, then streamed new columns.
    const TerrainType t = (activeWorldIdentityValid_ && state_ == GameState::Playing)
                              ? activeWorldTerrainType_
                              : terrainType_;
    if (t == TerrainType::Earth)
        genEarth_.Generate(g, x0, z0, x1, z1);
    else if (t == TerrainType::Flat)
        genFlat_.Generate(g, x0, z0, x1, z1);
    else if (t == TerrainType::Test)
        genTest_.Generate(g, x0, z0, x1, z1);
    else if (t == TerrainType::Shore)
        genShore_.Generate(g, x0, z0, x1, z1);
}

void Game::StreamGenThunk(void* user, GridData& grid, int x0, int z0, int x1, int z1) {
    if (!user) return;
    Game* self = static_cast<Game*>(user);
    self->GenerateColumnRange(grid, x0, z0, x1, z1, self->activeSaveSlot_);
}

void Game::LoadGameSettingsFile() {
    char path[512];
    GetSaveName(path, "game.dat");
    FileStream fs;
    if (!fs.Open(path, FileStream::Mode::Read)) {
        GAME_LOGI("No game.dat yet at %s", path);
        return;
    }
    GameSettings s;
    LoadGameSettings(s, fs);
    if (s.magic != 0 && s.magic != GameSettings::kMagic) return;
    int dd = s.drawDistance;
    if (dd < 0) dd = 0;
    if (dd > 3) dd = 2;
    drawDistancePending_ = (DrawDistance)dd;
    drawDistance_ = drawDistancePending_;
    int lq = s.leavesQuality;
    if (lq < 0) lq = 0;
    if (lq > 2) lq = 0;
    leavesQualityPending_ = (GridData::LeavesQuality)lq;
    leavesQualityApplied_ = leavesQualityPending_;
    grid_.SetLeavesQuality(leavesQualityApplied_);
    cloudsEnabled_ = s.clouds != 0;
    animatedWater_ = s.animatedWater != 0;
    fluidAnim.enabled = animatedWater_;
    int ss = s.screenSize;
    if (ss < 0) ss = 0;
    if (ss > 2) ss = 0;
    screenSizeEnum_ = static_cast<ScreenSizeEnum>(ss);
    pendingScreenSize_ = ss;
    // Binary: values in (-1, 1) exclusive are invalid → default for screen size.
    float sens = s.sensitivity;
    if (sens > -1.f && sens < 1.f) {
        // Match kiloblocks LoadGameSettings default path
        sens = (ss == 1) ? 1.9f : (ss == 2) ? 2.3f : 1.f;
    }
    sensitivity_ = sens;
    pendingSensitivity_ = sens;
    ApplyTouchSensitivity(sens);
    // Binary: currentGame == 100 means "no current world"
    if (s.currentGame >= 0 && s.currentGame < 64)
        activeSaveSlot_ = s.currentGame;
    else
        activeSaveSlot_ = 100; // none
}

bool Game::SaveWorld(int slot) {
    // Do not glReadPixels here — SaveWorld runs mid-play / on Create.
    // Thumbnails: Create countdown, OpenMenu, EnterGameList, app pause.
    char path[256];
    // Binary: save%02d.dat is EXP1 (StorageFile) of LZ4 columns
    GetSaveName(path, "save%02d.dat", slot);
    UpdateAndSaveGameHeader();
    UpdateAndSaveGameSettings(state_);
    return grid_.SaveWorld(path);
}
bool Game::LoadWorld(int slot) {
    char path[256];
    GetSaveName(path, "save%02d.dat", slot);
    if (!grid_.LoadWorld(path)) {
        // Legacy host ELW1 fallback
        GetSaveName(path, "world_%d.elw", slot);
        if (!grid_.LoadWorld(path)) return false;
    }
    // re-spawn player above terrain
    SpawnPlayer();
    return true;
}
