#pragma once
#include <string>
#include <vector>
#include <cstdint>

struct android_app;

// Android AAssetManager wrapper — APK assets are NOT real files
namespace Assets {
    void Init(android_app* app);
    bool Ready();
    // path relative to assets/ e.g. "textures/blocks.png" or "scenes/blocks.txt"
    bool ReadAll(const char* path, std::vector<uint8_t>& out);
    bool ReadText(const char* path, std::string& out);

    // Writable app files dir (internalDataPath on Android). Empty until Init.
    const char* FilesPath();
    // Join FilesPath + relative name for fopen of saves (game.dat, save%02d.dat).
    std::string ResolveWritePath(const char* relativeOrAbsolute);
}
