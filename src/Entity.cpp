#include "Entity.h"
#include "Camera.h"
#include "TreeBuilder.h" // BlockId
#include <cmath>
#include <algorithm>

int Entity::g_FreeEntityID = 1;

Entity::Entity(EntitySet* set) : set_(set), id_(g_FreeEntityID++) {}
Entity::~Entity() {}

void Entity::Init() {}
void Entity::Update() {}
void Entity::FixedUpdate(float) {}
void Entity::FixedPostUpdate() {}
void Entity::Load(Stream&, int) {}
void Entity::Save(Stream&) {}

Matrix4 Entity::GetTransform(int) {
    return Matrix4::Translation(position_);
}

// ---------------------------------------------------------------------------
// Collision solid test — shared by CheckGround / Move / StepSlideMove.
// Binary entity paths test material[+0x06] Col before GetCellCollisionBoxArray.
// FindFirstUsedCell (ray) does not — plants Col=0 remain breakable via array AABBs.
static bool CellIsSolidForEntity(const GridData& grid, int idx) {
    if (idx < 0 || idx >= (int)grid.cellTypes.size()) return false;
    unsigned char t = grid.cellTypes[idx];
    if (t == 0) return false;
    const Material* m = grid.GetMaterial((int)t);
    if (!m) return true;
    return m->col();
}

// Water, air, decorative plants and leaves do not block or support.
// ---------------------------------------------------------------------------
bool Entity::IsCollisionSolid(unsigned char t) {
    // World liquid is type 0 + state (not material id 5). Type 0 never collides here.
    return t != BlockId::Air &&
           t != BlockId::Flower1 && t != BlockId::Mushroom1 &&
           t != BlockId::Mushroom2 && t != BlockId::Leaves1 &&
           t != BlockId::Leaves2;
}

static bool AabbOverlap(float ax0, float ay0, float az0, float ax1, float ay1, float az1,
                        float bx0, float by0, float bz0, float bx1, float by1, float bz1) {
    return ax0 < bx1 && ax1 > bx0 && ay0 < by1 && ay1 > by0 && az0 < bz1 && az1 > bz0;
}

// ---------------------------------------------------------------------------
// Entity::CheckGround @ 0x5a750 (191 B) — CONFIRMED from pdf + pdg
//
// Binary:
//   start = entity position (feet origin +0x18/+0x1c/+0x20)
//   end   = (x, y - 0.001, z)          // constant @ 0x107e28
//   Trace AABB (extents at set+0x11c/+0x128) start→end
//   onGround (+0x15) = (hit fraction < 1.0)
//
// Equivalent voxel test: any solid cell under the horizontal footprint at
// y = feetY - 0.001. NO long-range snap — only the 1mm probe matches binary.
// ---------------------------------------------------------------------------
bool Entity::CheckGround() {
    if (!grid_) { onGround_ = false; return false; }

    // position_ = feet (world). Probe 1mm under the feet footprint.
    const float kGroundEps = 0.001f;
    const float halfW = size_.x * 0.5f;
    const float halfD = size_.z * 0.5f;
    const float px0 = position_.x - halfW;
    const float px1 = position_.x + halfW;
    const float pz0 = position_.z - halfD;
    const float pz1 = position_.z + halfD;
    const float py0 = position_.y - kGroundEps;
    const float py1 = position_.y;

    const int ix0 = (int)std::floor(px0);
    const int ix1 = (int)std::floor(px1 - 1e-6f);
    const int iz0 = (int)std::floor(pz0);
    const int iz1 = (int)std::floor(pz1 - 1e-6f);
    const int iy0 = (int)std::floor(py0);
    const int iy1 = (int)std::floor(py1 - 1e-9f);

    onGround_ = false;
    GridData::CellAabb boxes[16];
    for (int by = iy0; by <= iy1 && !onGround_; ++by)
    for (int bx = ix0; bx <= ix1 && !onGround_; ++bx)
    for (int bz = iz0; bz <= iz1 && !onGround_; ++bz) {
        int idx = grid_->CoordToIndex(bx, by, bz);
        if (idx < 0) continue;
        if (!CellIsSolidForEntity(*grid_, idx)) continue;
        int n = grid_->GetCellCollisionBoxArray(idx, boxes, 16);
        for (int i = 0; i < n; ++i) {
            if (AabbOverlap(px0, py0, pz0, px1, py1, pz1,
                            boxes[i].mn.x, boxes[i].mn.y, boxes[i].mn.z,
                            boxes[i].mx.x, boxes[i].mx.y, boxes[i].mx.z)) {
                onGround_ = true;
                break;
            }
        }
    }
    return onGround_;
}

bool Entity::CollidesAt(const Vector& pos) const {
    if (!grid_) return false;
    // position = feet; AABB grows upward by size_.y (body height).
    const float halfW = size_.x * 0.5f;
    const float halfD = size_.z * 0.5f;
    const float h = size_.y;
    const float px0 = pos.x - halfW, px1 = pos.x + halfW;
    const float py0 = pos.y, py1 = pos.y + h;
    const float pz0 = pos.z - halfD, pz1 = pos.z + halfD;
    const int x0 = (int)std::floor(px0);
    const int x1 = (int)std::floor(px1 - 1e-6f);
    const int y0 = (int)std::floor(py0);
    const int y1 = (int)std::floor(py1 - 1e-6f);
    const int z0 = (int)std::floor(pz0);
    const int z1 = (int)std::floor(pz1 - 1e-6f);
    GridData::CellAabb boxes[16];
    for (int bx = x0; bx <= x1; ++bx)
    for (int by = y0; by <= y1; ++by)
    for (int bz = z0; bz <= z1; ++bz) {
        int idx = grid_->CoordToIndex(bx, by, bz);
        if (idx < 0) continue;
        if (!CellIsSolidForEntity(*grid_, idx)) continue;
        int n = grid_->GetCellCollisionBoxArray(idx, boxes, 16);
        for (int i = 0; i < n; ++i) {
            if (AabbOverlap(px0, py0, pz0, px1, py1, pz1,
                            boxes[i].mn.x, boxes[i].mn.y, boxes[i].mn.z,
                            boxes[i].mx.x, boxes[i].mx.y, boxes[i].mx.z))
                return true;
        }
    }
    return false;
}

// Highest solid top under the footprint in (pos.y - maxDrop, pos.y].
// Block cell Y occupies [Y, Y+1); standing surface is Y+1.
bool Entity::FindSupportY(const Vector& pos, float maxDrop, float& outY) const {
    if (!grid_ || maxDrop <= 0.f) return false;
    const float halfW = size_.x * 0.5f;
    const float halfD = size_.z * 0.5f;
    const float minY = pos.y - maxDrop;
    const int ix0 = (int)std::floor(pos.x - halfW);
    const int ix1 = (int)std::floor(pos.x + halfW - 1e-6f);
    const int iz0 = (int)std::floor(pos.z - halfD);
    const int iz1 = (int)std::floor(pos.z + halfD - 1e-6f);
    // Cells whose tops can lie in (minY, pos.y]
    const int yLo = (int)std::floor(minY);
    const int yHi = (int)std::floor(pos.y - 1e-5f);
    float best = -1e30f;
    bool found = false;
    const float px0 = pos.x - halfW, px1 = pos.x + halfW;
    const float pz0 = pos.z - halfD, pz1 = pos.z + halfD;
    GridData::CellAabb boxes[16];
    for (int by = yLo; by <= yHi; ++by) {
        for (int bx = ix0; bx <= ix1; ++bx) {
            for (int bz = iz0; bz <= iz1; ++bz) {
                int idx = grid_->CoordToIndex(bx, by, bz);
                if (idx < 0) continue;
                if (!CellIsSolidForEntity(*grid_, idx)) continue;
                int n = grid_->GetCellCollisionBoxArray(idx, boxes, 16);
                for (int i = 0; i < n; ++i) {
                    if (px1 <= boxes[i].mn.x || px0 >= boxes[i].mx.x) continue;
                    if (pz1 <= boxes[i].mn.z || pz0 >= boxes[i].mx.z) continue;
                    float top = boxes[i].mx.y;
                    if (top <= minY + 1e-5f || top > pos.y + 1e-4f) continue;
                    if (top > best) best = top;
                    found = true;
                }
            }
        }
    }
    if (found) outY = best;
    return found;
}

bool Entity::TryMoveAxis(Vector& pos, float d, int axis) const {
    if (d == 0.f || !grid_) {
        if (axis == 0) pos.x += d;
        else if (axis == 1) pos.y += d;
        else pos.z += d;
        return true;
    }
    const bool stuck = CollidesAt(pos);
    auto at = [&](float t) {
        Vector p = pos;
        if (axis == 0) p.x += d * t;
        else if (axis == 1) p.y += d * t;
        else p.z += d * t;
        return p;
    };
    // Full step free, or already embedded → take the full delta (exit solid).
    if (!CollidesAt(at(1.f)) || stuck) {
        pos = at(1.f);
        return true;
    }
    // Blocked: binary-search the largest free fraction along this axis.
    // All-or-nothing rejection left the player floating a few mm above a
    // block top → onGround stayed false (jump delay / no jump after landings).
    float lo = 0.f, hi = 1.f;
    for (int i = 0; i < 12; ++i) {
        float mid = 0.5f * (lo + hi);
        if (CollidesAt(at(mid)))
            hi = mid;
        else
            lo = mid;
    }
    if (lo > 1e-5f) {
        pos = at(lo);
        return true; // partial move up to contact
    }
    return false;
}

// ---------------------------------------------------------------------------
// StepSlideMove @ 0xe0e80 — binary control flow (ghidra / pdg):
//
//   result = SlideMove(start → desiredEnd)
//   if (desiredEnd.y <= start.y) && (result blocked bit0) && stepHeight != 0:
//     upward Trace(start → start+(0,step,0)); require fraction ≥ 1 (clear)
//     elevStart = start + (0,step,0)
//     elevEnd   = desiredEnd + (0,step,0)
//     result = SlideMove(elevStart → elevEnd)
//     down Trace(result → (result.x, desiredEnd.y, result.z))
//     result.y = lerp(result.y, desiredEnd.y, downFraction)
//     if downFraction < 1: flags |= 2
//   write result to out (desiredEnd in binary is in/out)
//
// Entity::Move @ 0x5a810:
//   desired = pos + delta
//   r1 = StepSlideMove(..., stepSize, pos, desired)
//   if horiz(r1) < horiz(delta): r2 = StepSlideMove(..., smallStep, ...); pick better
//   pos = chosen
//   (velocity zero for floor/ceiling is done by caller via flags / vertical shortfall)
//
// Voxel stand-ins: axis TryMoveAxis for SlideMove; CollidesAt for Trace clear/hit.
// ---------------------------------------------------------------------------

// Axis-separated stand-in for SlideMove. Returns true if horizontal motion was
// blocked (could not take full dx/dz) — corresponds to binary blocked bit 0.
bool Entity::SlideMoveAxes(Vector& pos, float dx, float dy, float dz,
                           bool& blockedHoriz) const {
    blockedHoriz = false;
    const float x0 = pos.x, z0 = pos.z;
    TryMoveAxis(pos, dx, 0);
    TryMoveAxis(pos, dy, 1);
    TryMoveAxis(pos, dz, 2);
    const float gotX = pos.x - x0;
    const float gotZ = pos.z - z0;
    // Incomplete horizontal progress → blocked (bit 0).
    if (dx * dx + dz * dz > 1e-12f) {
        const float want2 = dx * dx + dz * dz;
        const float got2 = gotX * gotX + gotZ * gotZ;
        if (got2 + 1e-8f < want2)
            blockedHoriz = true;
    }
    return true;
}

// One full StepSlideMove for a given step height. Writes final position to out.
// Returns squared horizontal distance travelled from start (for Move's picker).
// outLanded: true if the step-down trace hit (fraction < 1) — floor contact.
float Entity::TryStepSlide(Vector& out, const Vector& start, const Vector& desiredEnd,
                           float step, bool& outLanded) const {
    outLanded = false;
    const float dx = desiredEnd.x - start.x;
    const float dy = desiredEnd.y - start.y;
    const float dz = desiredEnd.z - start.z;

    // --- first SlideMove(start → desiredEnd) ---
    Vector result = start;
    bool blocked = false;
    SlideMoveAxes(result, dx, dy, dz, blocked);

    // Binary gate: (desiredEnd.y <= start.y) && blocked && step != 0
    if (desiredEnd.y <= start.y && blocked && step > 0.f) {
        // Upward must be fully clear from start (fraction ≥ 1).
        Vector elevStart = start;
        elevStart.y += step;
        if (!CollidesAt(elevStart)) {
            Vector elevEnd = desiredEnd;
            elevEnd.y += step;

            // Slide at elevated height.
            Vector elev = elevStart;
            bool elevBlocked = false;
            SlideMoveAxes(elev, elevEnd.x - elevStart.x, elevEnd.y - elevStart.y,
                          elevEnd.z - elevStart.z, elevBlocked);
            (void)elevBlocked;

            // Downward toward original desiredEnd.y (binary low target).
            // Voxel: binary-search free y in [desiredEnd.y, elev.y].
            const float highY = elev.y;
            const float lowY = desiredEnd.y;
            Vector landed = elev;
            if (highY > lowY + 1e-6f) {
                Vector atLow = elev;
                atLow.y = lowY;
                if (!CollidesAt(atLow)) {
                    // Full clear down to desiredEnd.y — no contact.
                    landed.y = lowY;
                    outLanded = false;
                } else {
                    // Hit: approach contact from free side.
                    float lo = 0.f, hi = 1.f; // 0 = highY, 1 = lowY
                    for (int i = 0; i < 12; ++i) {
                        float mid = 0.5f * (lo + hi);
                        Vector t = elev;
                        t.y = highY + (lowY - highY) * mid;
                        if (CollidesAt(t))
                            hi = mid;
                        else
                            lo = mid;
                    }
                    landed.y = highY + (lowY - highY) * lo;
                    outLanded = true; // fraction < 1
                }
            } else {
                // elevated result already at or below low target
                if (CollidesAt(landed)) {
                    // should not happen if elev slide was free; reject step path
                } else {
                    outLanded = false;
                }
            }

            if (!CollidesAt(landed)) {
                result = landed;
            }
            // else keep first SlideMove result
        }
    }

    out = result;
    const float hx = result.x - start.x;
    const float hz = result.z - start.z;
    return hx * hx + hz * hz;
}

void Entity::Move(const Vector& delta) {
    if (!grid_) {
        position_.x += delta.x;
        position_.y += delta.y;
        position_.z += delta.z;
        return;
    }

    // Mild unstick only: nudge up if the AABB is embedded (no long-range
    // FindSupportY teleport — that was pulling the player onto distant tops).
    if (CollidesAt(position_)) {
        for (float up = 0.02f; up <= 1.05f; up += 0.02f) {
            Vector t = position_;
            t.y += up;
            if (!CollidesAt(t)) {
                position_ = t;
                break;
            }
        }
    }

    const Vector start = position_;
    Vector desired = start;
    desired.x += delta.x;
    desired.y += delta.y;
    desired.z += delta.z;

    // Entity::Move: try large step, then small step if first horiz is worse than
    // desired horiz; pick the result with greater horizontal travel from start.
    bool landed1 = false, landed2 = false;
    Vector r1, r2;
    const float h1 = TryStepSlide(r1, start, desired, stepSize_, landed1);
    float bestH = h1;
    Vector best = r1;
    bool bestLanded = landed1;

    const float desiredH2 = delta.x * delta.x + delta.z * delta.z;
    if (desiredH2 > 1e-12f && h1 + 1e-8f < desiredH2) {
        const float h2 = TryStepSlide(r2, start, desired, smallStepSize_, landed2);
        if (h2 > bestH) {
            best = r2;
            bestH = h2;
            bestLanded = landed2;
        }
    }

    // Floor / ceiling contact from vertical shortfall (primary slide path).
    // Binary uses Move return flags; we approximate: vertical not fully applied.
    if (delta.y != 0.f) {
        const float intendedY = start.y + delta.y;
        if (std::fabs(best.y - intendedY) > 1e-4f)
            velocity_.y = 0.f;
    }
    // Step-down contact (binary flags bit 2): also kill vertical velocity.
    // Do NOT zero vy when step path left us in air (outLanded == false) —
    // that was the levitation bug (hover with vy=0 until gravity rebuilt).
    if (bestLanded)
        velocity_.y = 0.f;

    position_ = best;
    CheckGround();
}

// --- EntityPlayer ---

EntityPlayer::EntityPlayer(EntityPlayerSet* set) : Entity(set) {
    // Defaults match binary ParamSet ctor @ 0x5e000 / start.scene until ApplyPlayerSetConfig
    size_ = Vector(0.49f, 1.75f, 0.49f);
    paramSets_[0] = PlayerParamSet{};
    paramSets_[1] = PlayerParamSet{2.f, 9.f, 9.f, 0.501f, 0.062625f, -4.9f, -2.f, 3.f};
    paramSets_[2] = PlayerParamSet{2.f, 9.f, 18.f, 0.501f, 0.062625f, 0.f, 0.f, 5.f};
    paramSets_[3] = PlayerParamSet{6.f, 18.f, 18.f, 0.501f, 0.062625f, -9.81f, -50.f, 5.f};
}

EntityPlayer::~EntityPlayer() {}

void EntityPlayer::Init() {
    Entity::Init();
    mode_ = Mode::Walk;
    horizSpeed_ = 0.f;
    lastMoveDirX_ = lastMoveDirZ_ = 0.f;
    velocity_ = Vector(0, 0, 0);
    flyVelForward_ = flyVelUp_ = flyVelStrafe_ = 0.f;
    jumpPressed_ = false;
    moveForward_ = moveStrafe_ = 0.f;
}

void EntityPlayer::ApplyPlayerSetConfig(const SceneEntityPlayerSetConfig& cfg) {
    for (int i = 0; i < 4; ++i)
        paramSets_[i] = cfg.paramSets[i];
    operationDistance_ = cfg.operationDistance;
    // INTENTIONAL DEVIATION (like SAU=1 gravity): binary OperationTime from
    // start.scene is 300 ms. Single-tap place/break felt sluggish vs Minecraft-
    // style creative (~150–200 ms). Keep scene value for reference but apply
    // a slightly shorter effective cooldown so tap and hold-repeat feel snappier.
    // Hold-to-repeat itself matches binary (flags stay true while held).
    operationTimeMs_ = cfg.operationTime;
    if (operationTimeMs_ > 180)
        operationTimeMs_ = 180; // was 300 in start.scene — deliberate trim
    // Host physics uses feet-origin position_. Camera is raised by eye height.
    // Scene LocalBBox is eye-relative in binary; map to feet-up AABB + eye offset:
    //   body height = Max.y - Min.y, eye above feet = -Min.y (≈ 1.5).
    bboxMinY_ = 0.f;
    eyeHeight_ = -cfg.localBBoxMin.y; // 1.5 from scene (-(-1.5))
    if (eyeHeight_ < 0.5f) eyeHeight_ = cfg.EyeHeightFromBBox();
    size_ = Vector(cfg.BodyWidth(), cfg.BodyHeight(), cfg.BodyWidth());
    flipX_ = cfg.flipXRotation;
    flipY_ = cfg.flipYRotation;
}

const PlayerParamSet& EntityPlayer::CurrentParamSet() const {
    int i = (int)mode_;
    if (i < 0 || i >= 4) i = 0;
    return paramSets_[i];
}

void EntityPlayer::SetYawPitch(float yaw, float pitch) {
    yaw_ = yaw;
    // Match binary clamps at 0x5b4e4 / 0x5b531: ±90 degrees (constants @ 0x107e40/44)
    if (pitch > 90.f) pitch = 90.f;
    if (pitch < -90.f) pitch = -90.f;
    pitch_ = pitch;
}

void EntityPlayer::SetMoveInput(float forward, float strafe, bool jump) {
    moveForward_ = forward;
    moveStrafe_ = strafe;
    jumpPressed_ = jump;
}

void EntityPlayer::UpdateMode() {
    // EntityPlayer::UpdateMode @ 0x5b040 — confirmed control flow:
    //   if EntityPlayerSet.flying → mode = 3 (Fly)
    //   else if mode was Fly → mode = 0, then re-evaluate environment
    //   else if OnLadder(...) → mode = 2
    //   else mode = IsUnderwater(eye/body) ? 1 : 0
    auto* pset = static_cast<EntityPlayerSet*>(set_);
    if (pset && pset->GetFlying()) {
        mode_ = Mode::Fly;
        return;
    }
    if (mode_ == Mode::Fly)
        mode_ = Mode::Walk;

    if (!grid_) {
        mode_ = Mode::Walk;
        return;
    }
    // OnLadder @ 0x7b090 / kiloblocks: lower 1m body vs ladder selection box + normal.
    Vector ladderN(0, 0, 0);
    if (grid_->OnLadder(position_, size_, Vector(0, 0, 0), &ladderN)) {
        mode_ = Mode::Ladder;
        ladderNx_ = ladderN.x;
        ladderNz_ = ladderN.z;
        return;
    }
    ladderNx_ = ladderNz_ = 0.f;
    // Sample just above feet so shallow water engages Swim.
    Vector sample = position_;
    sample.y += 0.2f;
    mode_ = grid_->IsUnderwater(sample) ? Mode::Swim : Mode::Walk;
}

// ---------------------------------------------------------------------------
// GetRotationVectors @ 0xb7190 (501 B)
//
// Binary / kiloblocks signature: (right, up, back, xRot=pitch, yRot=yaw).
// Third vector is BACK (camera −Z / behind the player):
//   back = (−sin(yaw)·cos(pitch), sin(pitch), cos(yaw)·cos(pitch))
//   at (0,0) → (0,0,+1). Look direction = −back; positive pitch looks DOWN.
//
// We expose LOOK direction as outForward (= −back) so movement and the view
// matrix share one vector. Old code used +back as "forward" → original saves
// appeared 180° rotated (yaw=0 looked +Z here, −Z in the original).
// ---------------------------------------------------------------------------
void GetRotationVectors(Vector& outRight, Vector& outUp, Vector& outForward,
                        float yawDegrees, float pitchDegrees) {
    const float kPi = 3.14159265358979323846f;
    const float kDeg2Rad = kPi / 180.f;
    float yr = yawDegrees * kDeg2Rad;
    float pr = pitchDegrees * kDeg2Rad;
    float cy = std::cos(yr), sy = std::sin(yr);
    float cp = std::cos(pr), sp = std::sin(pr);

    // Look XZ = −back so yaw=0 faces −Z (original EXPS / kiloblocks).
    // Pitch Y uses +sin(pitch): positive pitch looks UP. Touch path already does
    // ldy = −GetLookDeltaY(); with −sin, finger-down inverted the camera.
    outForward.x =  sy * cp;
    outForward.y =  sp;
    outForward.z = -cy * cp;

    // right = normalize(cross(look, worldUp))? Binary: right = Cross(up, back).
    // With look=−back and the planar formula below, yaw=0 → right=(+1,0,0),
    // matching kiloblocks Cross(up, back)=(1,0,0).
    outRight.x = -outForward.z;
    outRight.y = 0.f;
    outRight.z =  outForward.x;
    float rlen = std::sqrt(outRight.x * outRight.x + outRight.z * outRight.z);
    if (rlen > 1e-6f) {
        outRight.x /= rlen;
        outRight.z /= rlen;
    } else {
        // Looking straight up/down — stable right from yaw
        outRight.x = cy;
        outRight.y = 0.f;
        outRight.z = sy;
    }

    // up = cross(right, look)
    outUp.x = outRight.y * outForward.z - outRight.z * outForward.y;
    outUp.y = outRight.z * outForward.x - outRight.x * outForward.z;
    outUp.z = outRight.x * outForward.y - outRight.y * outForward.x;
}

// ---------------------------------------------------------------------------
// EntityPlayer::UpdateRotation @ 0x5b4a0 (214 B)
//
// Binary:
//   pitch (this+0xc0) += inputPitchDelta; clamp to [-90, +90]
//   yaw   (this+0xc4) += inputYawDelta;   wrap via ±360 into (-180, 180]
// Input deltas come from the look controller (edx+0x254 yaw, +0x258 pitch).
// ---------------------------------------------------------------------------
void EntityPlayer::UpdateRotation(float lookDeltaYaw, float lookDeltaPitch) {
    // Clamp per-frame delta so a single bad touch sample cannot spin 360°.
    if (lookDeltaYaw > 30.f) lookDeltaYaw = 30.f;
    if (lookDeltaYaw < -30.f) lookDeltaYaw = -30.f;
    if (lookDeltaPitch > 30.f) lookDeltaPitch = 30.f;
    if (lookDeltaPitch < -30.f) lookDeltaPitch = -30.f;

    pitch_ += lookDeltaPitch;
    // Stay away from exact ±90 to avoid basis singularity in GetRotationVectors
    if (pitch_ > 89.9f) pitch_ = 89.9f;
    if (pitch_ < -89.9f) pitch_ = -89.9f;

    yaw_ += lookDeltaYaw;
    // Binary wraps with constants 360 / -180 @ 0x107e48 / 0x107e4c
    while (yaw_ > 180.f) yaw_ -= 360.f;
    while (yaw_ <= -180.f) yaw_ += 360.f;
}

// ---------------------------------------------------------------------------
// EntityPlayer::UpdateCameraTransform @ 0x5b580 (1262 B)
//
// Hard lock: camera eye = player feet + eyeHeight; orientation from yaw/pitch.
// Every frame overwrites Camera position + basis so the view cannot drift.
// ---------------------------------------------------------------------------
void EntityPlayer::UpdateCameraTransform(Camera& camera) {
    Vector right, up, forward;
    GetRotationVectors(right, up, forward, yaw_, pitch_);
    Vector eye = GetEyePosition(); // feet + (0, eyeHeight_, 0)

    // Angles → internal basis, then force the GetRotationVectors result
    camera.SetYawPitch(yaw_, pitch_);
    camera.SetPosition(eye);
    camera.SetBasis(right, up, forward);
}

void EntityPlayer::UpdateCamera() {
    // Legacy no-arg stub; real work is UpdateCameraTransform(Camera&).
}


// Binary helper @ 0x5ad70 — accelerate/decelerate one float axis toward ±MaximumSpeed.
// pos/neg are exclusive direction flags; both or neither → decelerate to 0.
// ParamSet: +0 MaximumSpeed, +4 Acceleration, +8 Deceleration.
static void ApplyAxisVel(float& v, bool pos, bool neg,
                         float maxSpeed, float accel, float decel, float dt) {
    if (pos && !neg) {
        v += accel * dt;
        if (v > maxSpeed) v = maxSpeed;
        if (v < 0.f) {
            v += decel * dt;
            if (v > 0.f) v = 0.f;
        }
        return;
    }
    // Not pure-positive: decelerate positive component first
    if (v > 0.f) {
        v -= decel * dt;
        if (v < 0.f) v = 0.f;
    }
    if (neg && !pos) {
        v -= accel * dt;
        if (v < -maxSpeed) v = -maxSpeed;
    } else if (v < 0.f) {
        v += decel * dt;
        if (v > 0.f) v = 0.f;
    }
}

void EntityPlayer::FixedUpdate(float dt) {
    // 1) Resolve mode → selects ParamSets[mode] (binary UpdateMode then physics)
    // dt is a fixed substep (binary SimplePlayer::Update uses 0.02). Never derive
    // from display refresh rate or movement/jumps scale with Hz (90/144 faster, 30 slower).
    UpdateMode();
    const PlayerParamSet& ps = CurrentParamSet();
    if (dt < 1e-6f) dt = 1.f / 50.f;
    if (dt > 0.05f) dt = 0.05f;

    // 2) Vertical — from SimplePlayer::Update(ParamSet const&, float) @ 0xdc9b0
    //    ParamSet layout (scene / binary): +0 maxSpeed, +4 accel, +8 decel,
    //    +0xc step, +0x10 smallStep, +0x14 gravity, +0x18 gravityLimit, +0x1c jump
    //    Vertical state at SimplePlayer+0x1f4 (recovered as velocity_.y / +500 in pdg).
    //
    //    mode 0 Walk: gravity when airborne; on ground jump → vy = Jump
    //    mode 1 Swim: CONFIRMED
    //      if jump held:
    //        vy = min(MaximumSpeed, vy + Acceleration*dt)   // rise while holding
    //      else:
    //        vy += Gravity*dt                               // sink (ParamSets[1].Gravity=-4.9)
    //      if vy < GravityLimit:                            // soft floor at -2
    //        vy = min(GravityLimit, vy + Deceleration^2 * dt)
    //    mode 2 Ladder: jump held → vy = Jump, else 0 (binary)
    //    mode 3 Fly: separate path (accel along look; kept as prior RE)
    if (mode_ == Mode::Fly) {
        // EntityPlayer::UpdateMovement mode==3 @ 0x5ca88 — recovered from raw bytes:
        //   EPS flags (EntityPlayerSet::Update @ 0x5e4b0):
        //     +0x25c = W/Up (forward), +0x25d = S/Down (back),
        //     +0x25e = A/Left,         +0x25f = D/Right,
        //     +0x260 = Space (jump)
        //   Axes on player:
        //     +0xa8 strafe:  pos=+0x25f (D), neg=+0x25e (A)   always
        //     +0xb0 long:    pos=+0x25d (S), neg=+0x25c (W)   when !jump
        //     +0xac vertical:pos=+0x25c (W), neg=+0x25d (S)   when  jump
        //   When jump held: long axis only decelerates; W/S drive vertical
        //   (jump+W = up, jump+S = down). Helper @ 0x5ad70.
        // ParamSet = ParamSets[3] from start.scene.
        const bool keyW = moveForward_ >  1e-4f;
        const bool keyS = moveForward_ < -1e-4f;
        const bool keyD = moveStrafe_  >  1e-4f; // right
        const bool keyA = moveStrafe_  < -1e-4f; // left
        const bool keyJump = jumpPressed_;

        // +0xa8 strafe always: pos=D, neg=A
        ApplyAxisVel(flyVelStrafe_, keyD, keyA,
                     ps.maximumSpeed, ps.acceleration, ps.deceleration, dt);

        // Binary @ 0x5ca88: inactive axis only *decelerates* (ApplyAxisVel pos=0,neg=0)
        // with ParamSets[3] Accel/Decel/MaxSpeed from start.scene — never hard-zero
        // the active axis, and never clear jump mid-substep (that killed vertical).
        if (!keyJump) {
            ApplyAxisVel(flyVelForward_, keyW, keyS,
                         ps.maximumSpeed, ps.acceleration, ps.deceleration, dt);
            ApplyAxisVel(flyVelUp_, false, false,
                         ps.maximumSpeed, ps.acceleration, ps.deceleration, dt);
        } else {
            ApplyAxisVel(flyVelUp_, keyW, keyS,
                         ps.maximumSpeed, ps.acceleration, ps.deceleration, dt);
            ApplyAxisVel(flyVelForward_, false, false,
                         ps.maximumSpeed, ps.acceleration, ps.deceleration, dt);
        }
        velocity_.y = flyVelUp_;
    } else if (mode_ == Mode::Ladder) {
        // kiloblocks MODE_LADDER (ParamSets[2]: MaxSpeed=2 Accel=9 Decel=18 Gravity=0):
        //   velocity.y = moveUp ? maximumSpeed : 0
        //   horizontal still accelerates on XZ
        //   if Dot(ladderNormal, horizVel) < 0 (pushing into wall) → climb at |horiz|
        // W alone does NOT climb unless the look/strafe result pushes into the ladder.
        velocity_.y = jumpPressed_ ? ps.maximumSpeed : 0.f;
        // Horizontal intent is integrated below via horizSpeed_/lastMoveDir; also
        // compute world-space push for the climb boost after horiz is known.
        // (climb boost applied after horizontal speed update — see below)
    } else if (mode_ == Mode::Swim) {
        // SimplePlayer mode==1 @ 0xdc9b0
        // Standing on solid while submerged: impulse jump (ParamSet.Jump).
        // Free water: hold jump → accel up toward MaximumSpeed.
        // Impulse only when not already rising (avoids re-boost every frame).
        if (onGround_ && jumpPressed_ && velocity_.y <= 0.f) {
            velocity_.y = ps.jump;
            onGround_ = false;
        } else if (jumpPressed_ && !onGround_) {
            float vy = velocity_.y + ps.acceleration * dt;
            if (vy > ps.maximumSpeed)
                vy = ps.maximumSpeed;
            velocity_.y = vy;
        } else if (!onGround_) {
            velocity_.y += ps.gravity * dt;
        } else {
            velocity_.y = std::min(velocity_.y, 0.f);
        }
        if (velocity_.y < ps.gravityLimit) {
            float pulled = velocity_.y + ps.deceleration * ps.deceleration * dt;
            if (pulled > ps.gravityLimit)
                pulled = ps.gravityLimit;
            velocity_.y = pulled;
        }
    } else {
        // Walk — SimplePlayer mode 0:
        //   airborne: integrate gravity
        //   on ground + jump: set vy = Jump (hold-to-rejump on land is OK when
        //     CheckGround is the 1mm probe only — no long-range surface snap)
        // Guard velocity_.y <= 0 so a same-frame onGround flicker cannot stack
        // jump impulses into levitation.
        if (!onGround_) {
            velocity_.y += ps.gravity * dt;
            if (velocity_.y < ps.gravityLimit)
                velocity_.y = ps.gravityLimit;
        } else if (jumpPressed_ && velocity_.y <= 0.f) {
            velocity_.y = ps.jump;
            onGround_ = false;
        } else if (onGround_) {
            velocity_.y = std::min(velocity_.y, 0.f);
        }
    }

    // 3) Integrate position delta
    Vector delta(0.f, 0.f, 0.f);
    if (mode_ == Mode::Fly) {
        // Binary LAB_0006c431 integration with axes from mode-3 block @ 0x5ca88:
        //   +0xa8 = strafe (A/D), +0xb0 = longitudinal (W/S when !jump),
        //   +0xac = vertical   (W/S when  jump) — pure world Y, NOT look-pitch.
        // Horizontal basis uses yaw only (pitch forced 0): camera pitch must not
        // tilt XZ motion or inject Y from forward. Matches player report + binary
        // separation of +0xac from look direction.
        Vector right, upIgnored, forward;
        GetRotationVectors(right, upIgnored, forward, yaw_, /*pitch=*/0.f);
        // zero Y on horizontal basis (numerical safety)
        right.y = 0.f;
        forward.y = 0.f;
        float rlen = std::sqrt(right.x * right.x + right.z * right.z);
        if (rlen > 1e-6f) { right.x /= rlen; right.z /= rlen; }
        float flen = std::sqrt(forward.x * forward.x + forward.z * forward.z);
        if (flen > 1e-6f) { forward.x /= flen; forward.z /= flen; }

        delta.x = (right.x * flyVelStrafe_ + forward.x * flyVelForward_) * dt;
        delta.z = (right.z * flyVelStrafe_ + forward.z * flyVelForward_) * dt;
        delta.y = flyVelUp_ * dt; // +0xac only — jump+W up, jump+S down

        velocity_.x = right.x * flyVelStrafe_ + forward.x * flyVelForward_;
        velocity_.y = flyVelUp_;
        velocity_.z = right.z * flyVelStrafe_ + forward.z * flyVelForward_;
        horizSpeed_ = 0.f;
    } else {
        // Clear fly axes when not flying (binary leaves them but mode gate ignores)
        flyVelForward_ = flyVelStrafe_ = flyVelUp_ = 0.f;

        // Walk/swim/ladder horizontal — MaximumSpeed + Acceleration / Deceleration
        // SimplePlayer::Update @ 0xdc9b0: +0x1f0 along right, +0x1f8 along forward.
        //
        // Must use the same yaw→basis as fly/camera (GetRotationVectors). The old
        // hardcoded (−sin,cos) assumed look = +Z at yaw=0; after the −Z EXPS fix
        // that formula moved opposite to the camera (W only in walk inverted).
        //
        // BUG (fixed): on input release inputMag→0 zeroed *direction* while
        // horizSpeed_ was still decaying → delta = 0*speed = no slide at all.
        // Keep last non-zero direction while decelerating so Deceleration from
        // start.scene actually produces a short coast.
        Vector rightW, upW, forwardW;
        GetRotationVectors(rightW, upW, forwardW, yaw_, /*pitch=*/0.f);
        float ix = forwardW.x * moveForward_ + rightW.x * moveStrafe_;
        float iz = forwardW.z * moveForward_ + rightW.z * moveStrafe_;
        float ilen = std::sqrt(ix * ix + iz * iz);
        float inputMag = ilen;
        if (ilen > 1.f) { ix /= ilen; iz /= ilen; inputMag = 1.f; }
        else if (ilen > 1e-6f) { ix /= ilen; iz /= ilen; }

        if (inputMag > 1e-4f) {
            lastMoveDirX_ = ix;
            lastMoveDirZ_ = iz;
            horizSpeed_ += ps.acceleration * dt;
            if (horizSpeed_ > ps.maximumSpeed)
                horizSpeed_ = ps.maximumSpeed;
        } else {
            horizSpeed_ -= ps.deceleration * dt;
            if (horizSpeed_ < 0.f) horizSpeed_ = 0.f;
            ix = lastMoveDirX_;
            iz = lastMoveDirZ_;
        }

        delta.x = ix * horizSpeed_ * dt;
        delta.z = iz * horizSpeed_ * dt;
        delta.y = velocity_.y * dt;

        // Ladder climb-into-wall (kiloblocks): if horizontal velocity pushes into
        // the ladder normal, raise vertical speed to match |horiz| (capped).
        if (mode_ == Mode::Ladder) {
            float wx = ix * horizSpeed_;
            float wz = iz * horizSpeed_;
            float dot = ladderNx_ * wx + ladderNz_ * wz;
            if (dot < 0.f) {
                float speed = std::sqrt(wx * wx + wz * wz);
                if (speed > ps.maximumSpeed) speed = ps.maximumSpeed;
                if (velocity_.y < speed) {
                    velocity_.y = speed;
                    delta.y = velocity_.y * dt;
                }
            }
            // No gravity on ladder — if not climbing and not jumping, stay put vertically
            // (velocity_.y already 0 or maxSpeed from jump / push).
        }
    }

    // Entity::Move / StepSlideMove reads step from EntitySet +0x138/+0x13c;
    // ParamSet +0xc/+0x10 (binary defaults ≈0.501 / 0.0626). Push current set.
    SetStepSizes(ps.stepSize, ps.smallStepSize);
    Move(delta);
    // DO NOT clear jumpPressed_ here. FixedUpdate runs multiple 0.02 substeps per
    // display frame; clearing mid-frame made jump live only one substep → fly
    // vertical (and hold-climb) collapsed to ~0.02s of accel then zero. Input is
    // refreshed once per frame via SetMoveInput.

    // Advance action clock with this physics step (binary scene time; 0.02 → 20ms)
    actionClockMs_ += (int)(dt * 1000.f + 0.5f);
    if (actionClockMs_ < 0) actionClockMs_ = 0;

    // EntityPlayer::FixedUpdate @ 0x5b1d0 — apply pending mode 1 (break/place) and 3 (activate)
    if (pendingAction_ == 1 && grid_ && pendingCellIndex_ >= 0) {
        int wx = 0, wy = 0, wz = 0;
        // Decode linear index → world (same as GridData layout)
        int sx = grid_->sizeX, sy = grid_->sizeY;
        if (sx > 0 && sy > 0) {
            int lx = pendingCellIndex_ % sx;
            int ly = (pendingCellIndex_ / sx) % sy;
            int lz = pendingCellIndex_ / (sx * sy);
            wx = grid_->originX + lx;
            wy = grid_->originY + ly;
            wz = grid_->originZ + lz;
            grid_->SetCell(wx, wy, wz, pendingType_, pendingState_);
            grid_->ScheduleLiquidAfterPlace(wx, wy, wz, pendingState_);
            if (pendingType_ == 0)
                grid_->ScheduleSauCheck(wx, wy + 1, wz);
            else
                grid_->ScheduleSauCheck(wx, wy, wz);
        }
        pendingAction_ = 0;
    } else if (pendingAction_ == 3 && grid_ && pendingCellIndex_ >= 0) {
        {
            Vector r, u, f;
            GetRotationVectors(r, u, f, yaw_, /*pitch=*/0.f);
            grid_->ActivateCell(pendingCellIndex_, &f);
        }
        pendingAction_ = 0;
    }
}

void EntityPlayer::FixedPostUpdate() {
    // EntityPlayer::FixedPostUpdate @ 0x5ae50 — apply pending mode 2 (SAU place)
    if (pendingAction_ == 2 && grid_ && pendingCellIndex_ >= 0) {
        int sx = grid_->sizeX, sy = grid_->sizeY;
        if (sx > 0 && sy > 0) {
            int lx = pendingCellIndex_ % sx;
            int ly = (pendingCellIndex_ / sx) % sy;
            int lz = pendingCellIndex_ / (sx * sy);
            int wx = grid_->originX + lx;
            int wy = grid_->originY + ly;
            int wz = grid_->originZ + lz;
            grid_->SetCell(wx, wy, wz, pendingType_, pendingState_);
            grid_->ScheduleLiquidAfterPlace(wx, wy, wz, pendingState_);
            grid_->ScheduleSauCheck(wx, wy, wz);
        }
        pendingAction_ = 0;
    }
    CheckGround();
}

Matrix4 EntityPlayer::GetTransform(int) {
    Vector eye = position_;
    eye.y += eyeHeight_;
    return Matrix4::Translation(eye);
}

Vector EntityPlayer::GetEyePosition() const {
    return Vector(position_.x, position_.y + eyeHeight_, position_.z);
}

Vector EntityPlayer::GetLookDirection() const {
    Vector r, u, f;
    GetRotationVectors(r, u, f, yaw_, pitch_);
    return f;
}

void EntityPlayer::GetBasis(Vector& outRight, Vector& outUp, Vector& outForward) const {
    GetRotationVectors(outRight, outUp, outForward, yaw_, pitch_);
}

// EntityPlayer::TracePoint @ 0x5cdd0
// Binary: GridDataTraceResult::Clear(this+0xf0) then ray from eye along look
// for OperationDistance. Called every EntityPlayer::Update before AddOrDeleteBlock.
void EntityPlayer::TracePoint() {
    hitTrace_.Clear();
    if (!grid_) return;
    Vector eye = GetEyePosition();
    Vector dir = GetLookDirection();
    const float reach = operationDistance_;
    Vector to(eye.x + dir.x * reach, eye.y + dir.y * reach, eye.z + dir.z * reach);
    grid_->TracePoint(eye, to, hitTrace_, this);
}

// EntityPlayer::AddOrDeleteBlock @ 0x5cfb0
// Does NOT call SetCell. Queues pendingAction_ for FixedUpdate / FixedPostUpdate.
// Uses hitTrace_ from TracePoint (binary +0xf0 / +0x100). Cooldown +0x118.
void EntityPlayer::AddOrDeleteBlock(bool deleteMode, unsigned char placeType, bool activateMode) {
    if (!grid_) return;
    // Binary: TracePoint already ran this frame (Update). Use hit at +0xf0/+0x100.
    if (!hitTrace_.hit || hitTrace_.cellIndex < 0)
        return;

    // Activate (flag +0x264) — no cooldown gate in binary after place/break block
    if (activateMode) {
        pendingAction_ = 3;
        pendingCellIndex_ = hitTrace_.cellIndex;
        return;
    }

    // Cooldown: binary skips place/break when frameTime < +0x118
    if (actionClockMs_ < actionCooldownUntilMs_)
        return;

    if (deleteMode) {
        // mode 1 break @ 0x5d238
        pendingAction_ = 1;
        pendingCellIndex_ = hitTrace_.cellIndex;
        pendingType_ = 0;
        grid_->ConfigureAirState(hitTrace_.cellIndex, pendingState_);
        actionCooldownUntilMs_ = actionClockMs_ + operationTimeMs_;
        return;
    }

    // Place path @ 0x5d050
    if (placeType == 0)
        return;
    int addIdx = -1;
    unsigned char outFace = 0;
    unsigned char writeType = placeType;
    if (!grid_->GetAddingPosition(hitTrace_, placeType, addIdx, outFace, &writeType))
        return;
    Vector lookDir = GetLookDirection();
    if (!grid_->IsPossibleToAdd(hitTrace_, placeType, 0, &position_, &size_, &lookDir))
        return;

    Vector look = GetLookDirection();
    // ConfigureState fills pendingState_; SAU bool selects mode 1 vs 2
    bool sau = grid_->ComputeSauPlaceFlag(writeType, addIdx);
    pendingState_ = grid_->ConfigureState(hitTrace_, writeType, look);
    // Binary: mode = (sauOut ? 2 : 1) via sbb/add encoding — SAU→2, else→1
    // Disasm: cmp sau,1; sbb eax,eax; add eax,2 → sau==1 → 2, else → 1
    pendingAction_ = sau ? 2 : 1;
    // Wait — both still SetCell same cell; FixedPostUpdate handles mode 2, FixedUpdate mode 1.
    // Re-read: sau==1 → eax=2; sau!=1 → eax=1. SAU uses FixedPostUpdate path (mode 2).
    // Non-SAU uses FixedUpdate (mode 1). Keep as disasm.
    pendingCellIndex_ = addIdx;
    pendingType_ = writeType;
    // Binary @ 0x5d1f7: placeType==5 → type 0, state 0xc3c0 (lava source).
    // blocks.txt labels material 5 "Water", but the runtime place path is lava.
    if (writeType == 5) {
        pendingType_ = 0;
        pendingState_ = (unsigned short)(GridData::LAVA_SOURCE_STATE | GridData::STATE_BIT_4000);
    } else {
        // kiloblocks ConfigureState ends with SetLiquidState(place, state, dest…)
        // Gameplay place uses THIS path (not GridData::PlaceBlock) — merge is mandatory
        // or a lone liquid source is overwritten and only refilled from neighbours later.
        grid_->MergeLiquidFromCell(writeType, pendingState_, addIdx);
        // LavaBurns: place into lava → type 0, keep lava state (block never stays logged)
        if (GridData::IsLavaFluidState(pendingState_) && GridData::LavaBurns(writeType)) {
            pendingType_ = 0;
            // keep liquid bits; clear non-liquid orient from solid
            pendingState_ = (unsigned short)((pendingState_ & GridData::STATE_LIQUID_ANY)
                                             | 0xC000 | GridData::STATE_BIT_4000);
        }
    }
    // Binary always sets mode from sau: confirm again with ghidra:
    // *(this+0x11c) = 2 - (uint)(local_2d == false);
    // local_2d==false → 2-1=1; local_2d==true → 2-0=2
    pendingAction_ = sau ? 2 : 1;
    actionCooldownUntilMs_ = actionClockMs_ + operationTimeMs_;
}

// --- EntityPlayerSet ---

EntityPlayerSet::EntityPlayerSet() {
    // Binary ParamSet defaults; overwritten by Scene::Load EntityPlayerSet section
    config_.paramSets[0] = PlayerParamSet{};
    config_.paramSets[1] = PlayerParamSet{2.f, 9.f, 9.f, 0.501f, 0.062625f, -4.9f, -2.f, 3.f};
    config_.paramSets[2] = PlayerParamSet{2.f, 9.f, 18.f, 0.501f, 0.062625f, 0.f, 0.f, 5.f};
    config_.paramSets[3] = PlayerParamSet{6.f, 18.f, 18.f, 0.501f, 0.062625f, -9.81f, -50.f, 5.f};
}

void EntityPlayerSet::SetConfig(const SceneEntityPlayerSetConfig& cfg) {
    config_ = cfg;
    ApplyToLocalPlayer();
}

void EntityPlayerSet::ApplyToLocalPlayer() {
    if (local_)
        local_->ApplyPlayerSetConfig(config_);
}
