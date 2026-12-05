#include "TextureEffects.h"

namespace {
const int kFrameMs = 50;

bool AdvanceFrame(float dt, float& timeMs) {
    const int before = (int)(timeMs / kFrameMs);
    timeMs += dt * 1000.0f;
    return (int)(timeMs / kFrameMs) != before;
}

static void LoadPaletteFromTexture(const Texture& tex, std::vector<uint32_t>& out) {
    out.clear();
    if (!tex.Valid() || tex.Width() == 0) return;
    const uint8_t* p = tex.Pixels();
    const int n = (int)tex.Width() * (int)tex.Height();
    out.resize((size_t)n);
    for (int i = 0; i < n; ++i) {
        uint8_t r = p[i * 4 + 0], g = p[i * 4 + 1], b = p[i * 4 + 2], a = p[i * 4 + 3];
        out[(size_t)i] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    }
}
}  // namespace

bool WaterTextureEffect::Init(const Texture& sizeHint, const Texture& palette) {
    valid_ = false;
    if (sizeHint.Valid() && sizeHint.Width() > 0) {
        width_ = (int)sizeHint.Width();
        height_ = (int)sizeHint.Height();
    } else {
        width_ = height_ = 16;
    }
    LoadPaletteFromTexture(palette, palette_);
    if (palette_.empty()) return false;
    frameIndex_ = 0;
    timeMs_ = 0.f;
    noiseReady_ = false;
    valid_ = true;
    return true;
}

void WaterTextureEffect::Render(int frameIndex, ProceduralFrame& frame) {
    if (!noiseReady_) {
        noise_.Init(1, 4, 0x30, width_, height_);
        noise_.SetSquize(1, 1);
        noiseReady_ = true;
    }
    const int colors = (int)palette_.size();
    frame.width = width_;
    frame.height = height_;
    frame.pixels.resize((size_t)width_ * height_);
    const float* pool = noise_.GetPool(frameIndex);
    for (size_t i = 0; i < frame.pixels.size(); ++i) {
        float v = pool[i];
        v = 0.0f <= v ? 1.0f - v : v + 1.0f;
        int index = (int)((v - 0.6f) * (float)colors);
        if (index < 0) index = 0;
        else if (colors <= index) index = colors - 1;
        frame.pixels[i] = palette_[(size_t)index];
    }
}

bool WaterTextureEffect::Update(float dt, ProceduralFrame& frame) {
    if (!valid_ || !AdvanceFrame(dt, timeMs_)) return false;
    Render(frameIndex_++, frame);
    return true;
}

bool LavaTextureEffect::Init(const Texture& palette) {
    valid_ = false;
    width_ = height_ = 16;
    LoadPaletteFromTexture(palette, palette_);
    if (palette_.empty()) return false;
    frameIndex_ = 0;
    timeMs_ = 0.f;
    noiseReady_ = false;
    valid_ = true;
    return true;
}

void LavaTextureEffect::Render(int frameIndex, ProceduralFrame& frame) {
    if (!noiseReady_) {
        noise_.Init(2, 4, 0x60, width_, height_);
        noiseReady_ = true;
    }
    const int colors = (int)palette_.size();
    frame.width = width_;
    frame.height = height_;
    frame.pixels.resize((size_t)width_ * height_);
    const float* pool = noise_.GetPool(frameIndex);
    for (size_t i = 0; i < frame.pixels.size(); ++i) {
        int index = (int)((pool[i] * 0.65f + 0.5f) * (float)colors);
        if (index < 0) index = 0;
        else if (colors <= index) index = colors - 1;
        frame.pixels[i] = palette_[(size_t)index];
    }
}

bool LavaTextureEffect::Update(float dt, ProceduralFrame& frame) {
    if (!valid_ || !AdvanceFrame(dt, timeMs_)) return false;
    Render(frameIndex_++, frame);
    return true;
}
