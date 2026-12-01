// QD Coop — small math shared by the sync modules (distances, angles). Include after the SDK headers.
#pragma once
#include "SDK/CoreUObject_structs.hpp"

#include "qdcoop/net/Protocol.h"

#include <cmath>

namespace qd::sync {

inline float Dist(const SDK::FVector& a, const SDK::FVector& b) {
    const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
inline float Dist(const net::Vec3f& a, const net::Vec3f& b) {
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
inline float Dist(const SDK::FVector& a, const net::Vec3f& b) {
    const float dx = a.X - b.x, dy = a.Y - b.y, dz = a.Z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
inline net::Vec3f ToVec(const SDK::FVector& v) { return {v.X, v.Y, v.Z}; }
inline SDK::FVector ToFVector(const net::Vec3f& v) { return {v.x, v.y, v.z}; }

// Degrees into [-180, 180).
inline float NormalizeAxis(float a) {
    a = std::fmod(a + 180.0f, 360.0f);
    if (a < 0) a += 360.0f;
    return a - 180.0f;
}
// The short way round from a to b.
inline float LerpAngle(float a, float b, float t) { return NormalizeAxis(a + NormalizeAxis(b - a) * t); }

}  // namespace qd::sync
