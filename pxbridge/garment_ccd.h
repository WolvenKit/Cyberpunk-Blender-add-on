#pragma once

#include "garment_math.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace garment::detail {

struct DVec3 {
  double x, y, z;
  DVec3(double a = 0., double b = 0., double c = 0.) : x(a), y(b), z(c) {}
  explicit DVec3(const Vec3& v) : x(v.x), y(v.y), z(v.z) {}
  Vec3 single() const { return {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)}; }
};
inline DVec3 operator+(DVec3 a, DVec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline DVec3 operator-(DVec3 a, DVec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline DVec3 operator*(DVec3 a, double b) { return {a.x * b, a.y * b, a.z * b}; }
inline double dot(DVec3 a, DVec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline DVec3 cross(DVec3 a, DVec3 b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline double length(DVec3 v) { return std::sqrt(dot(v, v)); }
// The coplanarity cubic of moving points, after Bridson, Fedkiw and Anderson, SIGGRAPH 2002, section 6
inline std::array<double, 4> coplanarity(DVec3 r, DVec3 dr, DVec3 u, DVec3 du, DVec3 v, DVec3 dv) {
  const auto n0 = cross(u, v), n1 = cross(du, v) + cross(u, dv), n2 = cross(du, dv);
  return {dot(r, n0), dot(dr, n0) + dot(r, n1), dot(dr, n1) + dot(r, n2), dot(dr, n2)};
}
struct CoplanarRoots {
  std::array<double, 5> values{};
  int count = 0;
};
inline CoplanarRoots coplanarRoots(const std::array<double, 4>& c) {
  CoplanarRoots result;
  const double scale = std::max({std::fabs(c[0]), std::fabs(c[1]), std::fabs(c[2]), std::fabs(c[3])});
  if (scale <= 1.e-24) return result;
  const double eps = scale * 1.e-12;
  const std::array<double, 4> bernstein{c[0], c[0] + c[1] / 3., c[0] + 2. * c[1] / 3. + c[2] / 3.,
                                        c[0] + c[1] + c[2] + c[3]};
  if (*std::min_element(bernstein.begin(), bernstein.end()) > eps ||
      *std::max_element(bernstein.begin(), bernstein.end()) < -eps)
    return result;
  std::array<double, 4> bounds{0., 1., 1., 1.};
  int count = 2;
  auto boundary = [&](double t) {
    if (t > 0. && t < 1.) bounds[count++] = t;
  };
  if (std::fabs(c[3]) > eps) {
    const double d = c[2] * c[2] - 3. * c[3] * c[1];
    if (d >= 0.) {
      const double root = std::sqrt(d);
      boundary((-c[2] - root) / (3. * c[3]));
      boundary((-c[2] + root) / (3. * c[3]));
    }
  } else if (std::fabs(c[2]) > eps)
    boundary(-c[1] / (2. * c[2]));
  std::sort(bounds.begin(), bounds.begin() + count);
  auto value = [&](double t) { return ((c[3] * t + c[2]) * t + c[1]) * t + c[0]; };
  auto append = [&](double t) {
    if (t <= 1.e-8 || t > 1.) return;
    if (result.count && std::fabs(result.values[result.count - 1] - t) < 1.e-8) return;
    result.values[result.count++] = t;
  };
  for (int k = 0; k < count - 1; ++k) {
    double lo = bounds[k], hi = bounds[k + 1], f0 = value(lo), f1 = value(hi);
    if (std::fabs(f0) <= eps) append(lo);
    if (f0 * f1 < 0.) {
      for (int j = 0; j < 35; ++j) {
        const double mid = (lo + hi) * .5, f = value(mid);
        if ((f0 < 0.) == (f < 0.)) {
          lo = mid;
          f0 = f;
        } else
          hi = mid;
      }
      append((lo + hi) * .5);
    }
    if (std::fabs(f1) <= eps) append(bounds[k + 1]);
  }
  return result;
}
inline bool barycentricOnTriangle(const Vec3& p, const Vec3& a, const Vec3& b, const Vec3& c,
                           std::array<float, 3>& bary) {
  const auto u = DVec3(b) - DVec3(a), v = DVec3(c) - DVec3(a), r = DVec3(p) - DVec3(a), n = cross(u, v);
  const double area = dot(n, n);
  if (area <= 1.e-30) return false;
  const double beta = dot(cross(r, v), n) / area, gamma = dot(cross(u, r), n) / area;
  if (beta < -1.e-5 || gamma < -1.e-5 || beta + gamma > 1. + 1.e-5) return false;
  bary = {static_cast<float>(1. - beta - gamma), static_cast<float>(beta), static_cast<float>(gamma)};
  return true;
}
struct SweptTriangleHit {
  float time = 1.f;
  std::array<float, 3> bary{};
  BodyMesh::Feature feature = BodyMesh::Feature::Face;
  Vec3 normal{};
};
inline bool sweptPointTriangle(const Vec3& p0_, const Vec3& p1_, const Vec3& a0_, const Vec3& b0_, const Vec3& c0_,
                        const Vec3& a1_, const Vec3& b1_, const Vec3& c1_, SweptTriangleHit& hit) {
  const DVec3 p0(p0_), p1(p1_), a0(a0_), b0(b0_), c0(c0_), a1(a1_), b1(b1_), c1(c1_);
  const auto coefficients =
      coplanarity(p0 - a0, p1 - p0 - a1 + a0, b0 - a0, b1 - b0 - a1 + a0, c0 - a0, c1 - c0 - a1 + a0);
  const auto roots = coplanarRoots(coefficients);
  for (int k = 0; k < roots.count; ++k) {
    const double time = roots.values[k];
    const auto p = p0 + (p1 - p0) * time, a = a0 + (a1 - a0) * time, b = b0 + (b1 - b0) * time,
               c = c0 + (c1 - c0) * time;
    const auto u = b - a, v = c - a, r = p - a, n0 = cross(u, v);
    const double area = dot(n0, n0);
    if (area <= 1.e-30) continue;
    const double beta = dot(cross(r, v), n0) / area, gamma = dot(cross(u, r), n0) / area;
    if (beta < -1.e-7 || gamma < -1.e-7 || beta + gamma > 1. + 1.e-7) continue;
    auto n = n0 * (1. / std::sqrt(area));
    if (dot(p0 - a0 - (b0 - a0) * beta - (c0 - a0) * gamma, n) < 0.) n = n * -1.;
    const std::array<float, 3> bary{static_cast<float>(1. - beta - gamma), static_cast<float>(beta),
                                    static_cast<float>(gamma)};
    auto feature = BodyMesh::Feature::Face;
    if (bary[0] > 1.f - 1.e-6f)
      feature = BodyMesh::Feature::Vertex0;
    else if (bary[1] > 1.f - 1.e-6f)
      feature = BodyMesh::Feature::Vertex1;
    else if (bary[2] > 1.f - 1.e-6f)
      feature = BodyMesh::Feature::Vertex2;
    else if (bary[2] < 1.e-6f)
      feature = BodyMesh::Feature::Edge01;
    else if (bary[0] < 1.e-6f)
      feature = BodyMesh::Feature::Edge12;
    else if (bary[1] < 1.e-6f)
      feature = BodyMesh::Feature::Edge20;
    hit = {static_cast<float>(time), bary, feature, n.single()};
    return true;
  }
  if (*std::max_element(coefficients.begin(), coefficients.end(),
                        [](double a, double b) { return std::fabs(a) < std::fabs(b); }) == 0.) {
    const double speed = length(p1 - p0) + std::max({length(a1 - a0), length(b1 - b0), length(c1 - c0)});
    if (speed > 1.e-12) {
      double time = 0.;
      DVec3 direction{};
      for (int iteration = 0; iteration < 96; ++iteration) {
        const auto p = p0 + (p1 - p0) * time, a = a0 + (a1 - a0) * time, b = b0 + (b1 - b0) * time,
                   c = c0 + (c1 - c0) * time;
        BodyMesh::Feature feature;
        const auto point = closestPointOnTriangle(p.single(), a.single(), b.single(), c.single(), &feature);
        const auto delta = p - DVec3(point);
        const double distance = length(delta);
        if (distance <= 1.e-7) {
          std::array<float, 3> bary{};
          if (time > 1.e-8 && length(direction) > 1.e-12 &&
              barycentricOnTriangle(point, a.single(), b.single(), c.single(), bary)) {
            hit = {static_cast<float>(time), bary, feature, direction.single()};
            return true;
          }
          return false;
        }
        direction = delta * (1. / distance);
        time += .9 * distance / speed;
        if (time > 1.) break;
      }
    }
  }
  return false;
}
struct EdgePointPair {
  double first = 0., second = 0.;
  DVec3 delta{};
};
inline EdgePointPair closestEdgePoints(DVec3 a, DVec3 b, DVec3 c, DVec3 d) {
  const auto u = b - a, v = d - c, r = a - c;
  const double uu = dot(u, u), vv = dot(v, v), uv = dot(u, v), ur = dot(u, r), vr = dot(v, r);
  double s = 0., t = 0.;
  if (uu <= 1.e-24 && vv <= 1.e-24) return {s, t, r};
  if (uu <= 1.e-24)
    t = std::clamp(vr / vv, 0., 1.);
  else if (vv <= 1.e-24)
    s = std::clamp(-ur / uu, 0., 1.);
  else {
    const double det = uu * vv - uv * uv;
    if (det > 1.e-12 * uu * vv) s = std::clamp((uv * vr - vv * ur) / det, 0., 1.);
    t = (uv * s + vr) / vv;
    if (t < 0.) {
      t = 0.;
      s = std::clamp(-ur / uu, 0., 1.);
    } else if (t > 1.) {
      t = 1.;
      s = std::clamp((uv - ur) / uu, 0., 1.);
    }
  }
  return {s, t, r + u * s - v * t};
}
struct SweptEdgeHit {
  float time = 1.f, first = 0.f, second = 0.f;
  Vec3 normal{};
};
inline bool sweptEdgeEdges(const Vec3& a0_, const Vec3& b0_, const Vec3& c0_, const Vec3& d0_, const Vec3& a1_,
                    const Vec3& b1_, const Vec3& c1_, const Vec3& d1_, SweptEdgeHit& hit) {
  const DVec3 a0(a0_), b0(b0_), c0(c0_), d0(d0_), a1(a1_), b1(b1_), c1(c1_), d1(d1_);
  const auto coefficients =
      coplanarity(a0 - c0, a1 - a0 - c1 + c0, b0 - a0, b1 - b0 - a1 + a0, d0 - c0, d1 - d0 - c1 + c0);
  const auto roots = coplanarRoots(coefficients);
  for (int k = 0; k < roots.count; ++k) {
    const double time = roots.values[k];
    const auto a = a0 + (a1 - a0) * time, b = b0 + (b1 - b0) * time, c = c0 + (c1 - c0) * time,
               d = d0 + (d1 - d0) * time;
    const auto pair = closestEdgePoints(a, b, c, d);
    if (dot(pair.delta, pair.delta) > 1.e-14) continue;
    auto n = cross(b - a, d - c);
    const double norm = length(n);
    if (norm <= 1.e-14) continue;
    n = n * (1. / norm);
    if (dot(a0 + (b0 - a0) * pair.first - c0 - (d0 - c0) * pair.second, n) < 0.) n = n * -1.;
    hit = {static_cast<float>(time), static_cast<float>(pair.first), static_cast<float>(pair.second),
           n.single()};
    return true;
  }
  // Conservative advancement handles coplanar motion and parallel edge contact.
  if (*std::max_element(coefficients.begin(), coefficients.end(),
                        [](double a, double b) { return std::fabs(a) < std::fabs(b); }) != 0.)
    return false;
  const double speed =
      std::max(length(a1 - a0), length(b1 - b0)) + std::max(length(c1 - c0), length(d1 - d0));
  if (speed <= 1.e-12) return false;
  double time = 0.;
  DVec3 direction{};
  EdgePointPair pair;
  for (int iteration = 0; iteration < 96; ++iteration) {
    pair = closestEdgePoints(a0 + (a1 - a0) * time, b0 + (b1 - b0) * time, c0 + (c1 - c0) * time,
                             d0 + (d1 - d0) * time);
    const double distance = length(pair.delta);
    if (distance <= 1.e-7) {
      if (time <= 1.e-8 || length(direction) <= 1.e-12) return false;
      hit = {static_cast<float>(time), static_cast<float>(pair.first), static_cast<float>(pair.second),
             direction.single()};
      return true;
    }
    direction = pair.delta * (1. / distance);
    time += .9 * distance / speed;
    if (time > 1.) return false;
  }
  return false;
}

inline double triangleIntersectionSpan(const std::array<Vec3, 3>& first, const std::array<Vec3, 3>& second) {
  std::array<DVec3, 3> a{DVec3(first[0]), DVec3(first[1]), DVec3(first[2])},
      b{DVec3(second[0]), DVec3(second[1]), DVec3(second[2])};
  const auto na = cross(a[1] - a[0], a[2] - a[0]), nb = cross(b[1] - b[0], b[2] - b[0]);
  std::array<double, 3> da, db;
  for (int i = 0; i < 3; ++i) {
    da[i] = dot(a[i] - b[0], nb);
    db[i] = dot(b[i] - a[0], na);
  }
  auto outside = [](const auto& d) {
    return *std::min_element(d.begin(), d.end()) > 1.e-18 || *std::max_element(d.begin(), d.end()) < -1.e-18;
  };
  if (outside(da) || outside(db)) return 0.;
  std::array<DVec3, 6> hits;
  int count = 0;
  auto segment = [&](DVec3 first, DVec3 last, const std::array<DVec3, 3>& t) {
    const auto d = last - first, u = t[1] - t[0], v = t[2] - t[0], p = cross(d, v);
    const double det = dot(u, p);
    if (std::fabs(det) < 1.e-24) return;
    const auto r = first - t[0], q = cross(r, u);
    const double beta = dot(r, p) / det, gamma = dot(d, q) / det, s = dot(v, q) / det;
    if (s > 1.e-8 && s < 1. - 1.e-8 && beta >= -1.e-9 && gamma >= -1.e-9 && beta + gamma <= 1. + 1.e-9)
      hits[count++] = first + d * s;
  };
  for (int i = 0; i < 3; ++i) {
    segment(a[i], a[(i + 1) % 3], b);
    segment(b[i], b[(i + 1) % 3], a);
  }
  double span = 0.;
  for (int i = 0; i < count; ++i)
    for (int j = i + 1; j < count; ++j) span = std::max(span, dot(hits[i] - hits[j], hits[i] - hits[j]));
  return std::sqrt(span);
}

}  // namespace garment::detail
