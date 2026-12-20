#include "Assets.h"
#include "SkyBox.h"
#include "Scene.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace {
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr float kHalfPi = 1.57079632679489661923f;
constexpr uint32_t kLcgMul = 0x343FDu;
constexpr uint32_t kLcgAdd = 0x269EC3u;
}

uint32_t SkyBox::PackColor(float r, float g, float b, float a) {
    auto ch = [](float x) -> uint32_t {
        if (x < 0.f) x = 0.f;
        if (x > 1.f) x = 1.f;
        return (uint32_t)(x * 255.f + 0.5f);
    };
    return (ch(a) << 24) | (ch(b) << 16) | (ch(g) << 8) | ch(r);
}

void SkyBox::LoadResources() {
    // Paths from scene are "textures/sun.png" (assets-relative).
    auto load = [](Texture& tex, const std::string& path) {
        if (path.empty()) return;
        if (!tex.LoadPNGAsset(path.c_str())) {
            // fallback without folder prefix
            std::string base = path;
            size_t s = base.find_last_of('/');
            if (s != std::string::npos)
                tex.LoadPNGAsset(base.substr(s + 1).c_str());
        }
        // Black background → transparent (same idea as font alpha mask)
        tex.ConvertKeyBlackToAlpha();
        tex.EnsureUploaded();
    };
    load(sunTex_, sunTexPath_);
    load(moonTex_, moonTexPath_);
    starsBuilt_ = false;
    cachedDayFactor_ = -1.f;
    UpdateSkyMesh();
}

void SkyBox::ApplyConfig(const SceneSkyBoxConfig& cfg) {
    if (!cfg.present) return;
    sunriseBegin_ = cfg.sunriseBegin;
    sunriseEnd_   = cfg.sunriseEnd;
    sunsetBegin_  = cfg.sunsetBegin;
    sunsetEnd_    = cfg.sunsetEnd;
    dayLowerR_ = cfg.dayLowerR; dayLowerG_ = cfg.dayLowerG; dayLowerB_ = cfg.dayLowerB;
    dayUpperR_ = cfg.dayUpperR; dayUpperG_ = cfg.dayUpperG; dayUpperB_ = cfg.dayUpperB;
    nightLowerR_ = cfg.nightLowerR; nightLowerG_ = cfg.nightLowerG; nightLowerB_ = cfg.nightLowerB;
    nightUpperR_ = cfg.nightUpperR; nightUpperG_ = cfg.nightUpperG; nightUpperB_ = cfg.nightUpperB;
    horizon_ = cfg.horizon;
    if (!cfg.sunTextureFileName.empty()) sunTexPath_ = cfg.sunTextureFileName;
    if (!cfg.moonTextureFileName.empty()) moonTexPath_ = cfg.moonTextureFileName;
    sunScale_ = cfg.sunScale;
    moonScale_ = cfg.moonScale;
    numStars_ = cfg.numStars;
    starsSeed_ = cfg.starsSeed;
    if (cfg.scaleX > 0.1f) skyObjectScale_ = cfg.scaleX;
    starsBuilt_ = false;
    cachedDayFactor_ = -1.f;
    RecomputeDayFactor();
    UpdateSkyMesh();
}

void SkyBox::RecomputeDayFactor() {
    const float t = timeOfDay_;
    const float sb = sunriseBegin_, se = sunriseEnd_;
    const float xb = sunsetBegin_, xe = sunsetEnd_;
    if (t <= sb || t >= xe) { dayFactor_ = 0.f; return; }
    if (t >= se && t < xb) { dayFactor_ = 1.f; return; }
    if (t > sb && t < se) {
        float denom = se - sb;
        dayFactor_ = (denom > 1e-6f) ? (t - sb) / denom : 1.f;
        return;
    }
    float denom = xe - xb;
    dayFactor_ = (denom > 1e-6f) ? (xe - t) / denom : 0.f;
}

void SkyBox::SetTimeOfDay(float t) {
    timeOfDay_ = t - std::floor(t);
    RecomputeDayFactor();
    UpdateSkyMesh();
    if (starsBuilt_) RebuildStarsSubset();
}

Vector SkyBox::GetSunDirection() const {
    // Binary / kiloblocks SkyBox::Render3D:
    //   angle = 2π·t + π/2
    //   rotate about X; sun quad fixed at local (0,0,−16)
    //   → world direction (0, −sin(angle), −cos(angle))
    //     = (0, −cos(2πt), sin(2πt))
    // Old code used (xz·0.3, sin(2πt−π/2), xz·0.95) which tilted the orbit
    // out of the YZ plane → sun/moon looked shifted "counter-clockwise".
    const float t = timeOfDay_;
    const float c = std::cos(t * kTwoPi);
    const float s = std::sin(t * kTwoPi);
    return Vector(0.f, -c, s);
}

Vector SkyBox::GetMoonDirection() const {
    // Moon quad is at local +Z = opposite the sun (−Z).
    Vector d = GetSunDirection();
    return Vector(-d.x, -d.y, -d.z);
}

float SkyBox::GetSunIntensity() const {
    float elev = std::max(0.f, GetSunDirection().y);
    return std::max(dayFactor_ * elev, dayFactor_ * 0.15f);
}

float SkyBox::GetAmbientScale() const {
    return 0.12f + 0.88f * dayFactor_;
}

void SkyBox::GetSkyUpperColor(float& r, float& g, float& b) const {
    float f = dayFactor_;
    r = nightUpperR_ + (dayUpperR_ - nightUpperR_) * f;
    g = nightUpperG_ + (dayUpperG_ - nightUpperG_) * f;
    b = nightUpperB_ + (dayUpperB_ - nightUpperB_) * f;
}

void SkyBox::GetSkyLowerColor(float& r, float& g, float& b) const {
    float f = dayFactor_;
    r = nightLowerR_ + (dayLowerR_ - nightLowerR_) * f;
    g = nightLowerG_ + (dayLowerG_ - nightLowerG_) * f;
    b = nightLowerB_ + (dayLowerB_ - nightLowerB_) * f;
}

void SkyBox::GetSkyColor(float& r, float& g, float& b) const {
    float ur, ug, ub, lr, lg, lb;
    GetSkyUpperColor(ur, ug, ub);
    GetSkyLowerColor(lr, lg, lb);
    r = (ur + lr) * 0.5f; g = (ug + lg) * 0.5f; b = (ub + lb) * 0.5f;
}

void SkyBox::UpdateSkyMesh() {
    if (dayFactor_ == cachedDayFactor_ && horizonMesh_.IndexCount() > 0)
        return;
    cachedDayFactor_ = dayFactor_;
    float lr, lg, lb, ur, ug, ub;
    GetSkyLowerColor(lr, lg, lb);
    GetSkyUpperColor(ur, ug, ub);
    uint32_t colLo = PackColor(lr, lg, lb);
    uint32_t colHi = PackColor(ur, ug, ub);
    horizonMesh_.Clear();
    if (!horizon_) return;
    const float rad = skyObjectScale_ * 12.f;
    const float yLo = -skyObjectScale_ * 0.5f;
    const float yHi = skyObjectScale_ * 4.f;
    const int segs = 16;
    for (int i = 0; i < segs; ++i) {
        float a0 = (float)i / (float)segs * kTwoPi;
        float a1 = (float)(i + 1) / (float)segs * kTwoPi;
        float x0 = std::cos(a0) * rad, z0 = std::sin(a0) * rad;
        float x1 = std::cos(a1) * rad, z1 = std::sin(a1) * rad;
        PCT1Vertex v[4] = {
            {x0, yLo, z0, colLo, 0.f, 1.f},
            {x1, yLo, z1, colLo, 1.f, 1.f},
            {x1, yHi, z1, colHi, 1.f, 0.f},
            {x0, yHi, z0, colHi, 0.f, 0.f},
        };
        horizonMesh_.PushQuad(v);
    }
    for (int i = 0; i < segs; ++i) {
        float a0 = (float)i / (float)segs * kTwoPi;
        float a1 = (float)(i + 1) / (float)segs * kTwoPi;
        PCT1Vertex v[4] = {
            {0.f, yHi, 0.f, colHi, 0.5f, 0.5f},
            {std::cos(a0) * rad, yHi, std::sin(a0) * rad, colHi, 0.f, 0.f},
            {std::cos(a1) * rad, yHi, std::sin(a1) * rad, colHi, 1.f, 0.f},
            {0.f, yHi, 0.f, colHi, 0.5f, 0.5f},
        };
        horizonMesh_.PushQuad(v);
    }
}

void SkyBox::BuildSunMoonMeshes(const Vector& eye, const Vector& /*right*/, const Vector& /*up*/,
                                float /*dist*/, MeshBuffer& sunMesh, MeshBuffer& moonMesh) {
    // Binary / kiloblocks: sun and moon are NOT camera billboards.
    // Local sky frame: sun quad in XY at z = −16, moon at z = +16.
    // Whole frame is rotated about X by angle = 2π·t + π/2, then translated to eye.
    // Face normal stays in the orbital YZ plane — the disc does not yaw toward the camera.
    sunMesh.Clear();
    moonMesh.Clear();

    const float angle = timeOfDay_ * kTwoPi + kHalfPi;
    const float ca = std::cos(angle);
    const float sa = std::sin(angle);
    // Same X-rotation as kiloblocks matrix (y' = c·y + s·z, z' = −s·y + c·z).
    auto rotX = [&](float x, float y, float z, float& ox, float& oy, float& oz) {
        ox = x;
        oy = ca * y + sa * z;
        oz = -sa * y + ca * z;
    };

    auto emitBody = [&](MeshBuffer& mb, float scale, float localZ, float intensity) {
        if (intensity <= 0.02f) return;
        const float r = scale;
        // binary: corners (−r,−r,z), (r,−r,z), (r,r,z), (−r,r,z)  with r2 = r
        const float local[4][3] = {
            {-r, -r, localZ},
            { r, -r, localZ},
            { r,  r, localZ},
            {-r,  r, localZ},
        };
        // Grey modulated by day/night factor (binary DrawQuad grey | grey<<8 | grey<<16).
        float f = intensity * 255.f;
        if (f < 0.f) f = 0.f;
        if (f > 255.f) f = 255.f;
        const uint32_t g = (uint32_t)(f + 0.5f);
        const uint32_t col = 0xFF000000u | (g << 16) | (g << 8) | g; // AABBGGRR

        PCT1Vertex v[4];
        for (int i = 0; i < 4; ++i) {
            float ox, oy, oz;
            rotX(local[i][0], local[i][1], local[i][2], ox, oy, oz);
            // Binary local units are sky-object scale; −16 ≈ one "sky radius" unit.
            // Match visual distance to prior path by scaling with skyObjectScale_/16.
            const float k = (skyObjectScale_ > 0.1f) ? (skyObjectScale_ / 16.f) : 1.f;
            v[i].x = eye.x + ox * k;
            v[i].y = eye.y + oy * k;
            v[i].z = eye.z + oz * k;
            v[i].color = col;
        }
        // Binary DrawQuad kUV = {0,0, 1,0, 1,1, 0,1} for corners
        // (−r,−r)→(r,−r)→(r,r)→(−r,r). Prior mapping flipped V → vertical mirror.
        v[0].u = 0.f; v[0].v = 0.f;
        v[1].u = 1.f; v[1].v = 0.f;
        v[2].u = 1.f; v[2].v = 1.f;
        v[3].u = 0.f; v[3].v = 1.f;
        mb.PushQuad(v);
    };

    // Sun only while dayFactor > 0; moon while night. Matches binary gates.
    emitBody(sunMesh, sunScale_, -16.f, dayFactor_);
    emitBody(moonMesh, moonScale_, 16.f, 1.f - dayFactor_);
}

void SkyBox::EnsureStarsMesh() {
    if (starsBuilt_) return;
    starsBuilt_ = true;
    starsFullMesh_.Clear();
    starSortKeys_.clear();
    starOrder_.clear();
    if (numStars_ <= 0) return;

    // kiloblocks SkyLcgStep: (x * 0x343FD + 0x269EC3) * x  (note the final *x)
    auto skyLcg = [](uint32_t x) -> uint32_t {
        return (x * kLcgMul + kLcgAdd) * x;
    };
    auto rand15 = [](uint32_t v) -> int { return (int)((v >> 16) & 0x7FFF); };

    const uint32_t seed = (uint32_t)starsSeed_;
    uint32_t t = seed + 1;
    for (int k = 0; k < 5; ++k) t = skyLcg(t) + seed;
    const uint32_t s = skyLcg(t);

    const int n = numStars_;
    const float dist = skyObjectScale_ * 11.25f;
    // starMin/MaxScale defaults from binary scene (approx 0.4..1.2 in local units)
    const float starMinScale = 0.4f;
    const float starMaxScale = 1.2f;

    struct StarEntry { float theta, phi; float size; uint32_t col; uint16_t key; };
    std::vector<StarEntry> entries((size_t)n);
    uint32_t state = 1;
    for (int i = 0; i < n; ++i) {
        float x, y, z, len;
        do {
            const uint32_t r1 = skyLcg(state + s);
            const uint32_t r2 = skyLcg(r1 + s);
            const uint32_t r3 = skyLcg(r2 + s);
            state = r3;
            const float a = (float)rand15(r1) / 32767.f;
            const float b = (float)rand15(r2) / 32767.f;
            const float c = (float)rand15(r3) / 32767.f;
            x = (a + a) - 1.f;
            y = (b + b) - 1.f;
            z = (c + c) - 1.f;
            len = std::sqrt(x * x + y * y + z * z);
        } while (len < 0.001f);
        const float inv = 1.f / len;
        const float nx = x * inv, ny = y * inv, nz = z * inv;
        // kiloblocks: phi = atan2(-ny, -nz), theta = atan2(-r, nx)
        const float phi = std::atan2(-ny, -nz);
        const float r = std::sqrt(ny * ny + nz * nz);
        const float theta = std::atan2(-r, nx);
        float wrapped = phi;
        while (wrapped < 0.f) wrapped += kTwoPi;
        while (wrapped > kTwoPi) wrapped -= kTwoPi;
        entries[(size_t)i].theta = theta;
        entries[(size_t)i].phi = phi;
        entries[(size_t)i].key = (uint16_t)(int)((wrapped * 65535.f) / kTwoPi);
    }
    // sort by key (azimuth around sky axis)
    starOrder_.resize((size_t)n);
    starSortKeys_.resize((size_t)n);
    for (int i = 0; i < n; ++i) {
        starOrder_[(size_t)i] = i;
        starSortKeys_[(size_t)i] = entries[(size_t)i].key;
    }
    std::sort(starOrder_.begin(), starOrder_.end(), [&](int a, int b) {
        return starSortKeys_[(size_t)a] < starSortKeys_[(size_t)b];
    });

    // Build unit-sphere oriented quads in *local sky space* (before time rotation).
    // Size / color from the same LCG stream after direction generation.
    for (int oi = 0; oi < n; ++oi) {
        const StarEntry& e = entries[(size_t)starOrder_[(size_t)oi]];
        const uint32_t u = skyLcg(state + s);
        const float spin = ((float)rand15(u) / 32767.f) * 3.14159265f;
        state = skyLcg(u + s);
        const float rsz = (float)rand15(state) / 32767.f;
        const float size = (1.f - rsz) * starMinScale + rsz * starMaxScale;
        // Exact kiloblocks constants (0xAABBGGRR, R in low byte):
        //   small: 0xff71594f → R=0x4f G=0x59 B=0x71  (muted slate)
        //   large: 0xffa68a7f → R=0x7f G=0x8a B=0xa6
        // Previous channel swap (0xFF4F5971) made stars far too bright/cyan.
        const uint32_t col = (size <= starMinScale * 1.5f) ? 0xFF71594Fu : 0xFFA68A7Fu;

        const float ca = std::cos(spin), sa = std::sin(spin);
        const float ct = std::cos(e.theta), st = std::sin(e.theta);
        const float cp = std::cos(e.phi), sp = std::sin(e.phi);
        // kiloblocks corner offsets in local star plane, then rotated by theta/phi
        const float cs = ca * size, ss = sa * size;
        const float corner[4][2] = {
            { cs + -ss,  cs +  ss},
            {-ss + -cs,  cs + -ss},
            {-cs +  ss, -ss + -cs},
            { ss +  cs,  ss + -cs},
        };
        // Local star centre on unit sphere via theta/phi, then *dist.
        // Binary places stars in fixed local frame; Render3D rotates by angle about X.
        // Centre direction from theta/phi (inverse of their atan2 construction):
        //   nx = cos(theta)  (approx from atan2(-r,nx))
        // Keep unit vector from original sample path via reconstruction:
        const float nx = std::cos(e.theta); // along "x" of sky local
        const float nHoriz = -std::sin(e.theta);
        const float ny = nHoriz * (-std::sin(e.phi)); // matches phi = atan2(-ny,-nz)
        const float nz = nHoriz * (-std::cos(e.phi));
        float cx = nx * dist, cy = ny * dist, cz = nz * dist;

        // Orthonormal tangent basis for the quad (from kiloblocks rotation chain)
        // right/up in plane perpendicular to (nx,ny,nz)
        float bx = -ny, by = nx, bz = 0.f; // rough
        float bl = std::sqrt(bx * bx + by * by + bz * bz);
        if (bl < 1e-4f) { bx = 0.f; by = -nz; bz = ny; bl = std::sqrt(bx*bx+by*by+bz*bz); }
        if (bl > 1e-4f) { bx /= bl; by /= bl; bz /= bl; }
        float tx = by * nz - bz * ny;
        float ty = bz * nx - bx * nz;
        float tz = bx * ny - by * nx;

        PCT1Vertex q[4];
        for (int c = 0; c < 4; ++c) {
            const float ox = corner[c][0] * bx + corner[c][1] * tx;
            const float oy = corner[c][0] * by + corner[c][1] * ty;
            const float oz = corner[c][0] * bz + corner[c][1] * tz;
            q[c].x = cx + ox;
            q[c].y = cy + oy;
            q[c].z = cz + oz;
            q[c].color = col;
            q[c].u = (c == 0 || c == 3) ? 0.f : 1.f;
            q[c].v = (c == 0 || c == 1) ? 1.f : 0.f;
        }
        starsFullMesh_.PushQuad(q);
        starSortKeys_[(size_t)oi] = e.key;
    }
    RebuildStarsSubset();
}

void SkyBox::RebuildStarsSubset() {
    starsDrawMesh_.Clear();
    if (!starsBuilt_ || numStars_ <= 0) return;
    // kiloblocks: starAlpha = 1 - 1.8 * dayFactor
    float starAlpha = 1.f - 1.8f * dayFactor_;
    if (starAlpha <= 0.02f) return;
    if (starAlpha > 1.f) starAlpha = 1.f;

    // Binary rotates the whole star field by angle = 2πt + π/2 about X, then
    // draws only the band FindStarIndex(π−0.05 − angle) .. FindStarIndex(2π+0.05 − angle).
    const float angle = timeOfDay_ * kTwoPi + kHalfPi;
    const float ca = std::cos(angle), sa = std::sin(angle);
    auto rotX = [&](float x, float y, float z, float& ox, float& oy, float& oz) {
        // same as kiloblocks matrix: y' = c*y + s*z, z' = -s*y + c*z
        ox = x;
        oy = ca * y + sa * z;
        oz = -sa * y + ca * z;
    };

    // Visible band in sorted-key space (phi order). Approximate with a sliding
    // window of ~half the stars at night, shifted by angle.
    const int n = numStars_;
    int first = (int)(((3.09159279f - angle) / kTwoPi) * (float)n) % n;
    int last  = (int)(((6.33318567f - angle) / kTwoPi) * (float)n) % n;
    if (first < 0) first += n;
    if (last < 0) last += n;
    if (last < first) last += n;
    int count = last - first;
    if (count < 1) count = 1;
    if (count > n) count = n;

    const auto& srcV = starsFullMesh_.Vertices();
    if (srcV.size() < (size_t)n * 4) return;

    for (int k = 0; k < count; ++k) {
        int si = (first + k) % n;
        size_t baseVert = (size_t)si * 4;
        PCT1Vertex q[4] = { srcV[baseVert], srcV[baseVert + 1],
                            srcV[baseVert + 2], srcV[baseVert + 3] };
        for (int vi = 0; vi < 4; ++vi) {
            float ox, oy, oz;
            rotX(q[vi].x, q[vi].y, q[vi].z, ox, oy, oz);
            q[vi].x = ox; q[vi].y = oy; q[vi].z = oz;
            uint32_t c = q[vi].color;
            uint32_t a = (c >> 24) & 0xff;
            a = (uint32_t)((float)a * starAlpha);
            q[vi].color = (a << 24) | (c & 0x00FFFFFFu);
        }
        starsDrawMesh_.PushQuad(q);
    }
}
