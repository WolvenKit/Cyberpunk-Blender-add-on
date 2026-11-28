#pragma once

#include "garment_solver.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace garment::detail {

// Adds the milliseconds spent in its scope to a stage's timing, including the profiled stages it calls
struct ProfileScope {
  double* output;
  std::chrono::steady_clock::time_point start;
  ProfileScope(bool enabled, double& value) : output(enabled ? &value : nullptr) {
    if (output) start = std::chrono::steady_clock::now();
  }
  ~ProfileScope() {
    if (output) *output += std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
  }
};

inline Vec3 operator+(const Vec3& a, const Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(const Vec3& a, const Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(const Vec3& a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(const Vec3& a, const Vec3& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float length(const Vec3& a) { return std::sqrt(dot(a, a)); }
inline Vec3 minimum(const Vec3& a, const Vec3& b) {
  return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)};
}
inline Vec3 maximum(const Vec3& a, const Vec3& b) {
  return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)};
}
inline float axis(const Vec3& a, int index) { return index == 0 ? a.x : (index == 1 ? a.y : a.z); }

inline bool finite(const Vec3& value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

inline void requirePoints(const std::vector<Vec3>& values, const char* message) {
  for (const Vec3& value : values)
    if (!finite(value) || !std::isfinite(dot(value, value))) throw std::invalid_argument(message);
}

inline void requireNonnegative(float value, const char* message) {
  if (!std::isfinite(value) || value < 0.0f) throw std::invalid_argument(message);
}

// The closest point on a triangle, after Ericson, Real-Time Collision Detection, section 5.1.5
inline Vec3 closestPointOnTriangle(const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c,
                            BodyMesh::Feature* feature = nullptr) {
  using Feature = BodyMesh::Feature;
  auto result = [&](const Vec3& point, Feature region) {
    if (feature) *feature = region;
    return point;
  };
  const Vec3 ab = b - a, ac = c - a, ap = p - a;
  const float d1 = dot(ab, ap), d2 = dot(ac, ap);
  if (d1 <= 0.0f && d2 <= 0.0f) return result(a, Feature::Vertex0);
  const Vec3 bp = p - b;
  const float d3 = dot(ab, bp), d4 = dot(ac, bp);
  if (d3 >= 0.0f && d4 <= d3) return result(b, Feature::Vertex1);
  const float vc = d1 * d4 - d3 * d2;
  if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) return result(a + ab * (d1 / (d1 - d3)), Feature::Edge01);
  const Vec3 cp = p - c;
  const float d5 = dot(ab, cp), d6 = dot(ac, cp);
  if (d6 >= 0.0f && d5 <= d6) return result(c, Feature::Vertex2);
  const float vb = d5 * d2 - d1 * d6;
  if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) return result(a + ac * (d2 / (d2 - d6)), Feature::Edge20);
  const float va = d3 * d6 - d5 * d4;
  if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
    return result(b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6))), Feature::Edge12);
  }
  const float denominator = 1.0f / (va + vb + vc);
  return result(a + ab * (vb * denominator) + ac * (vc * denominator), Feature::Face);
}

}  // namespace garment::detail
