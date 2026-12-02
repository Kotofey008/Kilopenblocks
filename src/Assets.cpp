#include "Assets.h"
#include <cstring>
#include <cstdio>
#if defined(__ANDROID__)
#include <android/log.h>
#else
#include <cstdio>
#define ANDROID_LOG_INFO 0
#define ANDROID_LOG_ERROR 0
static inline int __android_log_print(int, const char*, const char* fmt, ...) {
    // host: quiet
    (void)fmt; return 0;
}
#endif

#if defined(__ANDROID__)
#include <android_native_app_glue.h>
#include <android/asset_manager.h>
#endif

#define LOGI(...) ((void)__android_log_print(ANDROID_LOG_INFO, "ExplorationLite", __VA_ARGS__))
#define LOGE(...) ((void)__android_log_print(ANDROID_LOG_ERROR, "ExplorationLite", __VA_ARGS__))

#if defined(__ANDROID__)
static AAssetManager* g_mgr = nullptr;
#endif
static std::string g_filesPath;

void Assets::Init(android_app* app) {
#if defined(__ANDROID__)
    g_mgr = (app && app->activity) ? app->activity->assetManager : nullptr;
    g_filesPath.clear();
    // Prefer /sdcard/Android/data/<pkg>/files/ (externalDataPath) — original save location.
    if (app && app->activity && app->activity->externalDataPath &&
        app->activity->externalDataPath[0])
        g_filesPath = app->activity->externalDataPath;
    else if (app && app->activity && app->activity->internalDataPath &&
             app->activity->internalDataPath[0])
        g_filesPath = app->activity->internalDataPath;
    LOGI("Assets::Init mgr=%p files=%s ext=%s int=%s", (void*)g_mgr, g_filesPath.c_str(),
         (app && app->activity && app->activity->externalDataPath) ? app->activity->externalDataPath : "-",
         (app && app->activity && app->activity->internalDataPath) ? app->activity->internalDataPath : "-");
#else
    (void)app;
    if (g_filesPath.empty())
        g_filesPath = ".";
#endif
}

const char* Assets::FilesPath() {
    return g_filesPath.c_str();
}

std::string Assets::ResolveWritePath(const char* relativeOrAbsolute) {
    if (!relativeOrAbsolute || !relativeOrAbsolute[0])
        return g_filesPath.empty() ? std::string(".") : g_filesPath;
    if (relativeOrAbsolute[0] == '/' || relativeOrAbsolute[0] == '\\' ||
        (relativeOrAbsolute[0] && relativeOrAbsolute[1] == ':'))
        return std::string(relativeOrAbsolute);
    if (g_filesPath.empty())
        return std::string(relativeOrAbsolute);
    char last = g_filesPath.back();
    if (last == '/' || last == '\\')
        return g_filesPath + relativeOrAbsolute;
    return g_filesPath + "/" + relativeOrAbsolute;
}

bool Assets::Ready() {
#if defined(__ANDROID__)
    return g_mgr != nullptr;
#else
    return true;
#endif
}

bool Assets::ReadAll(const char* path, std::vector<uint8_t>& out) {
    out.clear();
    if (!path) return false;
#if defined(__ANDROID__)
    if (!g_mgr) return false;
    // strip leading "assets/" if present
    const char* p = path;
    if (strncmp(p, "assets/", 7) == 0) p += 7;
    AAsset* asset = AAssetManager_open(g_mgr, p, AASSET_MODE_BUFFER);
    if (!asset) {
        LOGE("Asset open failed: %s", p);
        return false;
    }
    off_t len = AAsset_getLength(asset);
    if (len < 0) { AAsset_close(asset); return false; }
    out.resize((size_t)len);
    int rd = AAsset_read(asset, out.data(), (size_t)len);
    AAsset_close(asset);
    if (rd != (int)len) { out.clear(); return false; }
    LOGI("Asset loaded %s (%d bytes)", p, (int)len);
    return true;
#else
    // host: try path as-is and under assets/
    FILE* f = fopen(path, "rb");
    if (!f) {
        std::string alt = std::string("assets/") + path;
        f = fopen(alt.c_str(), "rb");
    }
    if (!f) return false;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    out.resize((size_t)n);
    fread(out.data(), 1, (size_t)n, f);
    fclose(f);
    return true;
#endif
}

bool Assets::ReadText(const char* path, std::string& out) {
    std::vector<uint8_t> buf;
    if (!ReadAll(path, buf)) return false;
    out.assign(reinterpret_cast<char*>(buf.data()), buf.size());
    return true;
}
