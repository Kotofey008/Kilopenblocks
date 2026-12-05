#pragma once
#include "Noise.h"
#include "Texture.h"
#include <cstdint>
#include <vector>

// Binary WaterTextureEffect / LavaTextureEffect: CPU noise → palette → Texture::Update.
// Frame step 50 ms (scene fixed step). Not UV scroll.

struct ProceduralFrame {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels; // ARGB packed as palette stores
};

class WaterTextureEffect {
public:
    WaterTextureEffect() = default;
    // textureFile gives size; paletteFile is colour ramp (width = colour count)
    bool Init(const Texture& sizeHint, const Texture& palette);
    bool Update(float dt, ProceduralFrame& frame);
    void Render(int frameIndex, ProceduralFrame& frame);
    bool IsValid() const { return valid_; }

private:
    std::vector<uint32_t> palette_; // ARGB
    PeriodicNoise noise_;
    bool noiseReady_ = false;
    int width_ = 16, height_ = 16;
    int frameIndex_ = 0;
    float timeMs_ = 0.f;
    bool valid_ = false;
};

// 2.0 ships no lava palette; 1.3.3 animates via LavaTextureEffect + lava_pal.png
class LavaTextureEffect {
public:
    LavaTextureEffect() = default;
    bool Init(const Texture& palette);
    bool Update(float dt, ProceduralFrame& frame);
    void Render(int frameIndex, ProceduralFrame& frame);
    bool IsValid() const { return valid_; }

private:
    std::vector<uint32_t> palette_;
    PeriodicNoise noise_;
    bool noiseReady_ = false;
    int width_ = 16, height_ = 16;
    int frameIndex_ = 0;
    float timeMs_ = 0.f;
    bool valid_ = false;
};
