#pragma once
#include <cmath>

constexpr float PI = 3.14159265358979323846f;

struct FVector {
    float x, y, z;
    FVector operator-(const FVector& o) const { return { x - o.x, y - o.y, z - o.z }; }
    FVector operator+(const FVector& o) const { return { x + o.x, y + o.y, z + o.z }; }
    FVector operator*(float s)          const { return { x * s, y * s, z * s }; }
    FVector operator*(const FVector& o) const { return { x * o.x, y * o.y, z * o.z }; } // component-wise
    float Dot(const FVector& o)  const { return x * o.x + y * o.y + z * o.z; }
    float Dist(const FVector& o) const {
        float dx = x - o.x, dy = y - o.y, dz = z - o.z;
        return sqrtf(dx * dx + dy * dy + dz * dz);
    }
};

struct FRotator { float Pitch, Yaw, Roll; };

struct alignas(16) FQuat { float x, y, z, w; };

// UE4 FTransform = 0x30 bytes
// 実レイアウト: FQuat Rotation@0x00 / FVector Translation@0x10 (+4pad) / FVector Scale3D@0x20 (+4pad)
struct FTransform {
    FQuat   Rotation;     // 0x00
    FVector Translation;  // 0x10
    float   _pad0;        // 0x1C
    FVector Scale3D;      // 0x20
    float   _pad1;        // 0x2C
};
static_assert(sizeof(FTransform) == 0x30, "FTransform size must be 0x30");
static_assert(offsetof(FTransform, Translation) == 0x10, "Translation @ 0x10");
static_assert(offsetof(FTransform, Scale3D) == 0x20, "Scale3D @ 0x20");

inline FVector Cross(const FVector& a, const FVector& b) {
    return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
}

inline FQuat QuatMul(const FQuat& a, const FQuat& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

inline FVector QuatRotate(const FQuat& q, const FVector& v) {
    FVector u{ q.x, q.y, q.z };
    FVector uv  = Cross(u, v);
    FVector uuv = Cross(u, uv);
    return v + (uv * q.w + uuv) * 2.f;
}

// A*B = Bを先に適用 (UEの TransformMultiply と同じ規則)
inline FTransform TransformMul(const FTransform& a, const FTransform& b) {
    FTransform r{};
    r.Rotation = QuatMul(a.Rotation, b.Rotation);
    r.Scale3D  = a.Scale3D * b.Scale3D;
    r.Translation = a.Translation + QuatRotate(a.Rotation, b.Translation * a.Scale3D);
    return r;
}

// ボーンのワールド座標 = BoneMatrix * ComponentToWorld
inline FVector BoneWorldPos(const FTransform& bone, const FTransform& compToWorld) {
    return TransformMul(bone, compToWorld).Translation;
}

// UE標準 WorldToScreen (POV方式)
inline bool WorldToScreen(const FVector& worldPos, const FVector& camLoc,
                          const FRotator& camRot, float fov,
                          int screenW, int screenH, float& outX, float& outY)
{
    float pitch = camRot.Pitch * PI / 180.f;
    float yaw   = camRot.Yaw   * PI / 180.f;
    float roll  = camRot.Roll  * PI / 180.f;
    float SP = sinf(pitch), CP = cosf(pitch);
    float SY = sinf(yaw),   CY = cosf(yaw);
    float SR = sinf(roll),  CR = cosf(roll);

    FVector axisX{ CP * CY, CP * SY, SP };                          // forward
    FVector axisY{ SR * SP * CY - CR * SY, SR * SP * SY + CR * CY, -SR * CP }; // right
    FVector axisZ{ -(CR * SP * CY + SR * SY), CY * SR - CR * SP * SY, CR * CP }; // up

    FVector delta = worldPos - camLoc;
    FVector t{ delta.Dot(axisY), delta.Dot(axisZ), delta.Dot(axisX) };
    if (t.z < 1.f) return false; // 背後

    float cx = screenW * 0.5f, cy = screenH * 0.5f;
    float f = cx / tanf(fov * PI / 360.f);
    outX = cx + t.x * f / t.z;
    outY = cy - t.y * f / t.z;
    return true;
}
