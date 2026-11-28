#include "garment_solver.h"
#include "garment_contact_workers.h"
#include "garment_math.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

namespace garment {
using namespace detail;

Solver::~Solver() = default;
namespace {

float boxDistanceSquared(const Vec3& p, const Vec3& lo, const Vec3& hi) {
  float result = 0.0f;
  for (int i = 0; i < 3; ++i) {
    const float value = axis(p, i);
    const float below = axis(lo, i) - value, above = value - axis(hi, i);
    const float gap = std::max(std::max(below, above), 0.0f);
    result += gap * gap;
  }
  return result;
}

bool segmentHitsBox(const Vec3& from, const Vec3& direction, const Vec3& lo, const Vec3& hi, float t_max) {
  float t0 = 0.0f, t1 = t_max;
  for (int i = 0; i < 3; ++i) {
    const float origin = axis(from, i), delta = axis(direction, i);
    if (std::fabs(delta) < 1.0e-12f) {
      if (origin < axis(lo, i) || origin > axis(hi, i)) return false;
      continue;
    }
    float near = (axis(lo, i) - origin) / delta, far = (axis(hi, i) - origin) / delta;
    if (near > far) std::swap(near, far);
    t0 = std::max(t0, near);
    t1 = std::min(t1, far);
    if (t0 > t1) return false;
  }
  return true;
}

// Moller-Trumbore intersection of a segment with a triangle
bool segmentTriangle(const Vec3& from, const Vec3& direction, const Vec3& a, const Vec3& b, const Vec3& c,
                     float t_max, float& t) {
  const Vec3 e1 = b - a, e2 = c - a;
  const Vec3 p = cross(direction, e2);
  const float determinant = dot(e1, p);
  if (std::fabs(determinant) < 1.0e-14f) return false;
  const float inverse = 1.0f / determinant;
  const Vec3 s = from - a;
  const float u = dot(s, p) * inverse;
  if (u < 0.0f || u > 1.0f) return false;
  const Vec3 q = cross(s, e1);
  const float v = dot(direction, q) * inverse;
  if (v < 0.0f || u + v > 1.0f) return false;
  t = dot(e2, q) * inverse;
  return t >= 0.0f && t <= t_max;
}

float cotangent(const Vec3& a, const Vec3& b) {
  const float sine = length(cross(a, b));
  return sine > 1.0e-12f ? dot(a, b) / sine : 0.0f;
}


}  // namespace

void BodyMesh::build(const std::vector<Vec3>& vertices, const std::vector<std::array<int, 3>>& triangles,
                     bool allow_degenerate) {
  requirePoints(vertices, "body vertices must be finite");
  BodyMesh next;
  next.vertices_ = vertices;
  next.triangles_ = triangles;
  next.normals_.resize(triangles.size());
  next.edge_indices_.resize(triangles.size());
  std::map<std::pair<int, int>, int> edges;
  std::vector<Vec3> centroids(triangles.size());
  for (std::size_t i = 0; i < triangles.size(); ++i) {
    const auto& t = triangles[i];
    for (int corner : t) {
      if (corner < 0 || static_cast<std::size_t>(corner) >= vertices.size())
        throw std::out_of_range("body triangle references a vertex outside the mesh");
    }
    const Vec3 &a = vertices[t[0]], &b = vertices[t[1]], &c = vertices[t[2]];
    const Vec3 n = cross(b - a, c - a);
    const float magnitude = length(n);
    if (!std::isfinite(magnitude)) throw std::invalid_argument("body triangle area overflow");
    if (magnitude <= 1.0e-12f) {
      if (!allow_degenerate) throw std::invalid_argument("body triangle is degenerate");
    }
    for (int j = 0; j < 3; ++j) {
      const auto key = std::minmax(t[j], t[(j + 1) % 3]);
      const auto entry = edges.emplace(key, static_cast<int>(edges.size()));
      next.edge_indices_[i][j] = entry.first->second;
    }
    centroids[i] = a + ((b - a) + (c - a)) * (1.0f / 3.0f);
    next.order_.push_back(static_cast<int>(i));
  }
  next.edge_normals_.resize(edges.size());
  next.updateNormals();
  if (!next.order_.empty()) {
    next.nodes_.reserve(2 * next.order_.size());
    next.buildNode(0, static_cast<int>(next.order_.size()), centroids);
  }
  *this = std::move(next);
}

void BodyMesh::updateNormals() {
  vertex_normals_.assign(vertices_.size(), Vec3{});
  std::fill(edge_normals_.begin(), edge_normals_.end(), Vec3{});
  for (std::size_t i = 0; i < triangles_.size(); ++i) {
    const auto& t = triangles_[i];
    const Vec3 area = cross(vertices_[t[1]] - vertices_[t[0]], vertices_[t[2]] - vertices_[t[0]]);
    const float magnitude = length(area);
    if (!std::isfinite(magnitude)) throw std::invalid_argument("body triangle area overflow");
    normals_[i] = magnitude > 1.0e-12f ? area * (1.0f / magnitude) : Vec3{};
    for (int j = 0; j < 3; ++j) {
      auto& edge = edge_normals_[edge_indices_[i][j]];
      edge = edge + normals_[i];
      const Vec3 a = vertices_[t[(j + 1) % 3]] - vertices_[t[j]];
      const Vec3 b = vertices_[t[(j + 2) % 3]] - vertices_[t[j]];
      const float angle = std::atan2(length(cross(a, b)), dot(a, b));
      auto& vertex = vertex_normals_[t[j]];
      vertex = vertex + normals_[i] * angle;
    }
  }
  surface_queries_valid_ = true;
}

// The angle-weighted pseudonormal of a body feature, after Baerentzen and Aanaes, IEEE TVCG 2005
Vec3 BodyMesh::featureNormal(int triangle, Feature feature) const {
  if (feature == Feature::Face) return normals_[triangle];
  Vec3 normal = normals_[triangle];
  const int index = static_cast<int>(feature);
  if (index >= static_cast<int>(Feature::Vertex0))
    normal = vertex_normals_[triangles_[triangle][index - static_cast<int>(Feature::Vertex0)]];
  else if (feature != Feature::Face)
    normal = edge_normals_[edge_indices_[triangle][index - static_cast<int>(Feature::Edge01)]];
  const float magnitude = length(normal);
  // Cancelling incident normals have no well-defined pseudonormal.
  return magnitude > 1.0e-8f ? normal * (1.0f / magnitude) : normals_[triangle];
}

void BodyMesh::refit(const std::vector<Vec3>& vertices, bool bounds_only) {
  if (vertices.size() != vertices_.size()) throw std::invalid_argument("refit cannot change vertex count");
  requirePoints(vertices, "refit vertices must be finite");
  vertices_ = vertices;
  surface_queries_valid_ = false;
  if (!bounds_only) updateNormals();
  // Parents precede children in the build order, so reverse traversal is bottom-up.
  for (auto it = nodes_.rbegin(); it != nodes_.rend(); ++it) {
    Node& node = *it;
    if (node.left >= 0) {
      node.lo = minimum(nodes_[node.left].lo, nodes_[node.right].lo);
      node.hi = maximum(nodes_[node.left].hi, nodes_[node.right].hi);
    } else {
      node.lo = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                 std::numeric_limits<float>::max()};
      node.hi = node.lo * -1.0f;
      for (int i = node.first; i < node.first + node.count; ++i)
        for (int corner : triangles_[order_[i]]) {
          node.lo = minimum(node.lo, vertices_[corner]);
          node.hi = maximum(node.hi, vertices_[corner]);
        }
    }
  }
}

void BodyMesh::refitSwept(const std::vector<Vec3>& previous, const std::vector<Vec3>& current) {
  if (previous.size() != vertices_.size() || current.size() != vertices_.size())
    throw std::invalid_argument("swept refit cannot change vertex count");
  requirePoints(previous, "swept refit previous vertices must be finite");
  requirePoints(current, "swept refit current vertices must be finite");
  vertices_ = current;
  surface_queries_valid_ = false;
  for (auto it = nodes_.rbegin(); it != nodes_.rend(); ++it) {
    Node& node = *it;
    if (node.left >= 0) {
      node.lo = minimum(nodes_[node.left].lo, nodes_[node.right].lo);
      node.hi = maximum(nodes_[node.left].hi, nodes_[node.right].hi);
    } else {
      node.lo = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                 std::numeric_limits<float>::max()};
      node.hi = node.lo * -1.0f;
      for (int i = node.first; i < node.first + node.count; ++i)
        for (int corner : triangles_[order_[i]]) {
          node.lo = minimum(node.lo, minimum(previous[corner], current[corner]));
          node.hi = maximum(node.hi, maximum(previous[corner], current[corner]));
        }
    }
  }
}

void BodyMesh::querySegment(const Vec3& from, const Vec3& to, float radius,
                            std::vector<int>& triangles) const {
  triangles.clear();
  if (nodes_.empty()) return;
  const Vec3 direction = to - from;
  const Vec3 padding{radius, radius, radius};
  int stack[128];
  int depth = 0;
  stack[depth++] = 0;
  while (depth) {
    const Node& node = nodes_[stack[--depth]];
    if (!segmentHitsBox(from, direction, node.lo - padding, node.hi + padding, 1.0f)) continue;
    if (node.left < 0) {
      for (int i = node.first; i < node.first + node.count; ++i) triangles.push_back(order_[i]);
    } else {
      if (depth + 2 > 128) throw std::runtime_error("body BVH is too deep");
      stack[depth++] = node.right;
      stack[depth++] = node.left;
    }
  }
}

void BodyMesh::query(const Vec3& point, float radius, std::vector<int>& triangles) const {
  triangles.clear();
  if (nodes_.empty()) return;
  const float radius2 = radius * radius;
  int stack[128];
  int depth = 0;
  stack[depth++] = 0;
  while (depth) {
    const Node& node = nodes_[stack[--depth]];
    if (boxDistanceSquared(point, node.lo, node.hi) > radius2) continue;
    if (node.left < 0) {
      for (int i = node.first; i < node.first + node.count; ++i) triangles.push_back(order_[i]);
    } else {
      if (depth + 2 > 128) throw std::runtime_error("body BVH is too deep");
      stack[depth++] = node.right;
      stack[depth++] = node.left;
    }
  }
}

int BodyMesh::buildNode(int first, int count, std::vector<Vec3>& centroids) {
  Node node;
  node.lo = {std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
             std::numeric_limits<float>::max()};
  node.hi = node.lo * -1.0f;
  Vec3 centroid_lo = node.lo, centroid_hi = node.hi;
  for (int i = first; i < first + count; ++i) {
    for (int corner : triangles_[order_[i]]) {
      node.lo = minimum(node.lo, vertices_[corner]);
      node.hi = maximum(node.hi, vertices_[corner]);
    }
    centroid_lo = minimum(centroid_lo, centroids[order_[i]]);
    centroid_hi = maximum(centroid_hi, centroids[order_[i]]);
  }
  const int index = static_cast<int>(nodes_.size());
  nodes_.push_back(node);
  if (count <= 4) {
    nodes_[index].first = first;
    nodes_[index].count = count;
    return index;
  }
  const Vec3 extent = centroid_hi - centroid_lo;
  const int split = extent.x >= extent.y && extent.x >= extent.z ? 0 : (extent.y >= extent.z ? 1 : 2);
  const int half = count / 2;
  std::nth_element(order_.begin() + first, order_.begin() + first + half, order_.begin() + first + count,
                   [&](int a, int b) { return axis(centroids[a], split) < axis(centroids[b], split); });
  const int left = buildNode(first, half, centroids);
  const int right = buildNode(first + half, count - half, centroids);
  nodes_[index].left = left;
  nodes_[index].right = right;
  return index;
}

bool BodyMesh::closest(const Vec3& point, float max_distance, Hit& hit) const {
  if (!surface_queries_valid_) throw std::logic_error("surface query after bounds-only refit");
  if (nodes_.empty()) return false;
  float best = max_distance * max_distance;
  bool found = false;
  int stack[128];
  int depth = 0;
  stack[depth++] = 0;
  while (depth) {
    const Node& node = nodes_[stack[--depth]];
    if (boxDistanceSquared(point, node.lo, node.hi) > best) continue;
    if (node.left < 0) {
      for (int i = node.first; i < node.first + node.count; ++i) {
        const auto& t = triangles_[order_[i]];
        if (dot(normals_[order_[i]], normals_[order_[i]]) == 0.0f) continue;
        Feature feature;
        const Vec3 q =
            closestPointOnTriangle(point, vertices_[t[0]], vertices_[t[1]], vertices_[t[2]], &feature);
        const Vec3 d = point - q;
        const float distance = dot(d, d);
        if (distance <= best) {
          best = distance;
          found = true;
          hit.point = q;
          hit.feature = feature;
          hit.normal = featureNormal(order_[i], feature);
          hit.triangle = order_[i];
        }
      }
      continue;
    }
    const Node &left = nodes_[node.left], &right = nodes_[node.right];
    const float dl = boxDistanceSquared(point, left.lo, left.hi);
    const float dr = boxDistanceSquared(point, right.lo, right.hi);
    if (depth + 2 > 128) throw std::runtime_error("body BVH is too deep");
    if (dl < dr) {
      stack[depth++] = node.right;
      stack[depth++] = node.left;
    } else {
      stack[depth++] = node.left;
      stack[depth++] = node.right;
    }
  }
  if (found) hit.distance = std::sqrt(best);
  return found;
}

bool BodyMesh::segment(const Vec3& from, const Vec3& to, Hit& hit) const {
  if (!surface_queries_valid_) throw std::logic_error("surface query after bounds-only refit");
  if (nodes_.empty()) return false;
  const Vec3 direction = to - from;
  float best = 1.0f;
  bool found = false;
  int stack[128];
  int depth = 0;
  stack[depth++] = 0;
  while (depth) {
    const Node& node = nodes_[stack[--depth]];
    if (!segmentHitsBox(from, direction, node.lo, node.hi, best)) continue;
    if (node.left < 0) {
      for (int i = node.first; i < node.first + node.count; ++i) {
        const auto& t = triangles_[order_[i]];
        float parameter = 0.0f;
        if (segmentTriangle(from, direction, vertices_[t[0]], vertices_[t[1]], vertices_[t[2]], best,
                            parameter)) {
          best = parameter;
          found = true;
          hit.point = from + direction * parameter;
          closestPointOnTriangle(hit.point, vertices_[t[0]], vertices_[t[1]], vertices_[t[2]], &hit.feature);
          hit.normal = featureNormal(order_[i], hit.feature);
          hit.triangle = order_[i];
        }
      }
      continue;
    }
    if (depth + 2 > 128) throw std::runtime_error("body BVH is too deep");
    stack[depth++] = node.left;
    stack[depth++] = node.right;
  }
  if (found) hit.distance = best * length(direction);
  return found;
}

Solver::Solver(const std::vector<Vec3>& positions, const std::vector<std::array<int, 3>>& triangles,
               const std::vector<std::array<float, 2>>& rest_uv, float density) {
  if (positions.size() != rest_uv.size())
    throw std::invalid_argument("positions and rest_uv differ in length");
  requirePoints(positions, "cloth positions must be finite");
  if (positions.empty() || triangles.empty())
    throw std::invalid_argument("cloth needs particles and triangles");
  for (const auto& uv : rest_uv)
    if (!std::isfinite(uv[0]) || !std::isfinite(uv[1]))
      throw std::invalid_argument("rest coordinates must be finite");
  if (!std::isfinite(density) || !(density > 0.0f))
    throw std::invalid_argument("areal density must be positive");
  const std::size_t count = positions.size();
  x_ = positions;
  previous_ = positions;
  v_.assign(count, Vec3{});
  body_contacts_.resize(count);
  contact_correction_.resize(count);
  std::vector<float> mass(count, 0.0f);
  auto rest = [&](int index) { return Vec3{rest_uv[index][0], rest_uv[index][1], 0.0f}; };
  rest_uv_ = rest_uv;
  density_ = density;

  std::map<std::pair<int, int>, std::vector<std::pair<int, int>>> edges;
  std::set<std::array<int, 3>> unique_triangles;
  triangles_ = triangles;
  steam_scales_.assign(triangles.size(), {1.0f, 1.0f});
  steam_relaxation_.assign(triangles.size(), 0.0f);
  steam_heat_.assign(triangles.size(), 0.0f);
  for (std::size_t t = 0; t < triangles.size(); ++t) {
    const auto& tri = triangles[t];
    for (int corner : tri) {
      if (corner < 0 || static_cast<std::size_t>(corner) >= count) {
        throw std::out_of_range("cloth triangle references a particle outside the mesh");
      }
    }
    const float area = 0.5f * length(cross(rest(tri[1]) - rest(tri[0]), rest(tri[2]) - rest(tri[0])));
    if (!std::isfinite(area) || area <= 1.0e-12f)
      throw std::invalid_argument("cloth rest triangle is degenerate");
    auto canonical = tri;
    std::sort(canonical.begin(), canonical.end());
    if (!unique_triangles.insert(canonical).second) throw std::invalid_argument("duplicate cloth triangle");
    for (int corner : tri) mass[corner] += density * area / 3.0f;
    for (int e = 0; e < 3; ++e) {
      const int a = tri[e], b = tri[(e + 1) % 3], opposite = tri[(e + 2) % 3];
      edges[{std::min(a, b), std::max(a, b)}].push_back({static_cast<int>(t), opposite});
    }
  }
  w_.resize(count);
  for (std::size_t i = 0; i < count; ++i) {
    if (!(mass[i] > 0.0f) || !std::isfinite(1.0f / mass[i]) || !std::isfinite(mass[i]))
      throw std::invalid_argument("cloth particle has invalid mass or no incident triangle");
    w_[i] = 1.0f / mass[i];
  }
  base_w_ = w_;

  for (const auto& [key, faces] : edges) {
    if (faces.size() > 2) throw std::invalid_argument("cloth edge is non-manifold");
    edge_support_counts_[key] = static_cast<int>(faces.size());
    stretch_.push_back({key.first, key.second, length(rest(key.second) - rest(key.first))});
    if (faces.size() == 1) boundary_edges_[key] = faces[0];
    if (faces.size() != 2) continue;
    // Bergou et al. 2006: for a flat rest hinge the cotangent-weighted sum
    // K = sum_j k_j x_j vanishes. The energy 1/2 D |K|^2 / (A0 + A1) summed over
    // hinges converges to the plate energy 1/2 D integral(kappa^2), so bending
    // stiffness is the plate stiffness D in N*m.
    const int x0 = key.first, x1 = key.second, x2 = faces[0].second, x3 = faces[1].second;
    const Vec3 e0 = rest(x1) - rest(x0), e1 = rest(x2) - rest(x0), e2 = rest(x3) - rest(x0);
    const Vec3 e3 = rest(x2) - rest(x1), e4 = rest(x3) - rest(x1);
    const float a0 = 0.5f * length(cross(e0, e1)), a1 = 0.5f * length(cross(e0, e2));
    if (a0 + a1 <= 1.0e-12f) continue;
    const float c01 = cotangent(e0, e1), c02 = cotangent(e0, e2);
    const float c03 = cotangent(e0 * -1.0f, e3), c04 = cotangent(e0 * -1.0f, e4);
    bending_.push_back({{x0, x1, x2, x3},
                        {c03 + c04, c01 + c02, -c01 - c03, -c02 - c04},
                        1.0f / (a0 + a1),
                        {faces[0].first, faces[1].first}});
  }
  rebuildSelfExclusions();
}

void Solver::assignMasses(const std::vector<float>& triangle_density) {
  std::vector<float> mass(x_.size(), 0.0f);
  for (std::size_t t = 0; t < triangles_.size(); ++t) {
    const auto& tri = triangles_[t];
    const Vec3 a{rest_uv_[tri[0]][0], rest_uv_[tri[0]][1], 0.0f};
    const Vec3 b{rest_uv_[tri[1]][0], rest_uv_[tri[1]][1], 0.0f};
    const Vec3 c{rest_uv_[tri[2]][0], rest_uv_[tri[2]][1], 0.0f};
    const float area = 0.5f * length(cross(b - a, c - a));
    for (int corner : tri) mass[corner] += triangle_density[t] * area / 3.0f;
  }
  std::vector<float> inverse(x_.size());
  for (std::size_t i = 0; i < x_.size(); ++i) {
    if (!(mass[i] > 0.0f) || !std::isfinite(mass[i]) || !std::isfinite(1.0f / mass[i]))
      throw std::invalid_argument("cloth particle has invalid mass");
    inverse[i] = 1.0f / mass[i];
  }
  for (std::size_t i = 0; i < x_.size(); ++i) {
    const bool pinned = w_[i] == 0.0f && base_w_[i] > 0.0f;
    base_w_[i] = inverse[i];
    w_[i] = pinned ? 0.0f : inverse[i];
  }
}

void Solver::setFabrics(const std::vector<int>& triangle_fabric, const std::vector<Fabric>& fabrics) {
  if (triangle_fabric.size() != triangles_.size())
    throw std::invalid_argument("one fabric index per cloth triangle is required");
  if (fabrics.empty()) throw std::invalid_argument("at least one fabric is required");
  for (const Fabric& fabric : fabrics) {
    for (float stiffness : {fabric.warp_stiffness, fabric.weft_stiffness, fabric.shear_stiffness})
      if (std::isnan(stiffness) || stiffness < 0.0f)
        throw std::invalid_argument("fabric stiffness must be nonnegative, or infinity for inextensible");
    requireNonnegative(fabric.bending_stiffness, "fabric bending stiffness must be finite and nonnegative");
    if (!std::isfinite(fabric.density) || !(fabric.density > 0.0f))
      throw std::invalid_argument("fabric density must be finite and positive");
    if (!std::isfinite(fabric.grain_angle)) throw std::invalid_argument("fabric grain angle must be finite");
  }
  std::vector<Membrane> next(triangles_.size());
  std::vector<float> density(triangles_.size());
  for (std::size_t t = 0; t < triangles_.size(); ++t) {
    const int index = triangle_fabric[t];
    if (index < 0 || static_cast<std::size_t>(index) >= fabrics.size())
      throw std::out_of_range("cloth triangle references a fabric outside the list");
    const Fabric& fabric = fabrics[index];
    density[t] = fabric.density;
    const auto& tri = triangles_[t];
    // Rest corners in the grain frame: rotate the pattern by -grain_angle so
    // the warp direction becomes +u.
    const float cosine = std::cos(fabric.grain_angle), sine = std::sin(fabric.grain_angle);
    std::array<std::array<float, 2>, 3> r;
    for (int k = 0; k < 3; ++k) {
      const auto& uv = rest_uv_[tri[k]];
      r[k] = {cosine * uv[0] + sine * uv[1], -sine * uv[0] + cosine * uv[1]};
    }
    const float d00 = r[1][0] - r[0][0], d01 = r[2][0] - r[0][0];
    const float d10 = r[1][1] - r[0][1], d11 = r[2][1] - r[0][1];
    const float determinant = d00 * d11 - d01 * d10;
    if (!std::isfinite(determinant) || std::fabs(determinant) <= 1.0e-12f)
      throw std::invalid_argument("cloth rest triangle is degenerate");
    const float i00 = d11 / determinant, i01 = -d01 / determinant;
    const float i10 = -d10 / determinant, i11 = d00 / determinant;
    Membrane& m = next[t];
    m.v = tri;
    m.base_warp = {-(i00 + i10), i00, i10};
    m.base_weft = {-(i01 + i11), i01, i11};
    m.area = 0.5f * std::fabs(determinant);
    m.fabric = index;
    applySteamScale(m, steam_scales_[t]);
  }
  const auto saved_w = w_, saved_base = base_w_;
  try {
    assignMasses(density);
  } catch (...) {
    w_ = saved_w;
    base_w_ = saved_base;
    throw;
  }
  membranes_.swap(next);
  membrane_lambda_.assign(membranes_.size(), {0.0f, 0.0f, 0.0f});
  fabrics_ = fabrics;
}

void Solver::applySteamScale(Membrane& membrane, const std::array<float, 2>& scale) {
  for (float value : scale)
    if (!std::isfinite(value) || !(value > 0.0f))
      throw std::invalid_argument("Steam length ratios must be finite and positive");
  // F_e = F * diag(1 / s_warp, 1 / s_weft). Both integration modes consume
  // these coefficients. Original reference area retains the material's mass
  // and stiffness measure; painting does not change the authored pattern.
  for (int k = 1; k < 3; ++k) {
    membrane.warp[k] = membrane.base_warp[k] / scale[0];
    membrane.weft[k] = membrane.base_weft[k] / scale[1];
  }
  membrane.warp[0] = -(membrane.warp[1] + membrane.warp[2]);
  membrane.weft[0] = -(membrane.weft[1] + membrane.weft[2]);
  for (int k = 0; k < 3; ++k) {
    if (!std::isfinite(membrane.warp[k]) || !std::isfinite(membrane.weft[k]))
      throw std::invalid_argument("Steam rest metric exceeds the solver range");
  }
}

void Solver::setSteamScales(const std::vector<std::array<float, 2>>& scales) {
  if (!usesFabrics()) throw std::logic_error("Steam requires fabric strain constraints");
  if (scales.size() != triangles_.size())
    throw std::invalid_argument("one Steam warp/weft ratio per cloth triangle is required");
  auto next = membranes_;
  auto next_scales = scales;
  for (std::size_t t = 0; t < next.size(); ++t) applySteamScale(next[t], scales[t]);
  membranes_.swap(next);
  steam_scales_.swap(next_scales);
  std::fill(membrane_lambda_.begin(), membrane_lambda_.end(), std::array<float, 3>{0.0f, 0.0f, 0.0f});
}

void Solver::updateSteamScales(const std::vector<int>& triangles,
                               const std::vector<std::array<float, 2>>& scales) {
  if (!usesFabrics()) throw std::logic_error("Steam requires fabric strain constraints");
  if (triangles.size() != scales.size())
    throw std::invalid_argument("Steam triangle indices and ratios differ in length");
  std::unordered_set<int> selected;
  std::vector<Membrane> next;
  next.reserve(triangles.size());
  for (std::size_t i = 0; i < triangles.size(); ++i) {
    const int triangle = triangles[i];
    if (triangle < 0 || static_cast<std::size_t>(triangle) >= triangles_.size())
      throw std::out_of_range("Steam triangle index is outside the cloth mesh");
    if (!selected.insert(triangle).second)
      throw std::invalid_argument("Steam triangle indices must be unique");
    next.push_back(membranes_[triangle]);
    applySteamScale(next.back(), scales[i]);
  }
  for (std::size_t i = 0; i < triangles.size(); ++i) {
    const int triangle = triangles[i];
    membranes_[triangle] = next[i];
    steam_scales_[triangle] = scales[i];
    membrane_lambda_[triangle] = {0.0f, 0.0f, 0.0f};
  }
}

void Solver::clearSteam() {
  setSteamScales(std::vector<std::array<float, 2>>(triangles_.size(), {1.0f, 1.0f}));
  std::fill(steam_relaxation_.begin(), steam_relaxation_.end(), 0.0f);
  std::fill(steam_heat_.begin(), steam_heat_.end(), 0.0f);
}

void Solver::setSteamTreatment(const std::vector<std::array<float, 2>>& scales,
                               const std::vector<float>& relaxation) {
  if (scales.size() != triangles_.size())
    throw std::invalid_argument("one Steam treatment per cloth triangle is required");
  std::vector<int> triangles(scales.size());
  std::iota(triangles.begin(), triangles.end(), 0);
  updateSteamTreatment(triangles, scales, relaxation);
}

void Solver::updateSteamTreatment(const std::vector<int>& triangles,
                                  const std::vector<std::array<float, 2>>& scales,
                                  const std::vector<float>& relaxation) {
  if (relaxation.size() != triangles.size())
    throw std::invalid_argument("Steam relaxation count does not match selected triangles");
  for (float dose : relaxation)
    if (!std::isfinite(dose) || dose < 0.0f || dose > 1.0f)
      throw std::invalid_argument("Steam relaxation must be within 0..1");
  // Validate the entire rest-metric update before publishing either treatment field.
  updateSteamScales(triangles, scales);
  for (std::size_t i = 0; i < triangles.size(); ++i) {
    const auto triangle = static_cast<std::size_t>(triangles[i]);
    const float increase = relaxation[i] - steam_relaxation_[triangle];
    steam_heat_[triangle] = increase > 0.0f
                                ? std::max(steam_heat_[triangle], std::min(1.0f, increase * 40.0f))
                            : increase < 0.0f ? 0.0f
                                              : steam_heat_[triangle];
    steam_relaxation_[triangle] = relaxation[i];
  }
}

void Solver::clearFabrics() {
  assignMasses(std::vector<float>(triangles_.size(), density_));
  membranes_.clear();
  membrane_lambda_.clear();
  std::fill(steam_scales_.begin(), steam_scales_.end(), std::array<float, 2>{1.0f, 1.0f});
  std::fill(steam_relaxation_.begin(), steam_relaxation_.end(), 0.0f);
  std::fill(steam_heat_.begin(), steam_heat_.end(), 0.0f);
  fabrics_.clear();
}

void Solver::setBody(const std::vector<Vec3>& vertices, const std::vector<std::array<int, 3>>& triangles) {
  body_.build(vertices, triangles);
}

void Solver::setSewing(const std::vector<std::array<int, 2>>& pairs, const std::vector<float>& rest_lengths,
                       const std::vector<float>& strength, const std::vector<std::uint8_t>& folded,
                       const std::vector<std::array<int,4>>& hinges, const std::vector<std::uint8_t>& hinge_folded) {
  if ((!rest_lengths.empty() && rest_lengths.size() != pairs.size()) ||
      (!strength.empty() && strength.size() != pairs.size()) ||
      (!folded.empty() && folded.size() != pairs.size()))
    throw std::invalid_argument("one rest length, strength and fold flag per stitch is required");
  std::map<std::pair<int, int>, float> remaining;
  for (const Seam& seam : seams_) remaining[std::minmax(seam.a, seam.b)] = seam.remaining;
  std::vector<Seam> next;
  std::set<std::pair<int, int>> unique;
  for (std::size_t i = 0; i < pairs.size(); ++i) {
    const auto& pair = pairs[i];
    if (pair[0] < 0 || pair[1] < 0 || static_cast<std::size_t>(std::max(pair[0], pair[1])) >= x_.size())
      throw std::out_of_range("seam pair references a particle outside the mesh");
    if (pair[0] == pair[1]) throw std::invalid_argument("seam cannot join a particle to itself");
    const auto key = std::minmax(pair[0], pair[1]);
    if (!unique.insert(key).second) throw std::invalid_argument("duplicate seam pair");
    const float rest = rest_lengths.empty() ? -1.0f : rest_lengths[i];
    const float factor = strength.empty() ? 1.0f : strength[i];
    if (!rest_lengths.empty()) requireNonnegative(rest, "stitch rest lengths must be finite and nonnegative");
    if (!std::isfinite(factor) || factor < 0.0f || factor > 1.0f)
      throw std::invalid_argument("stitch strength must be within 0..1");
    const float closed = rest < 0.0f ? settings_.sew_rest : rest;
    requireNonnegative(closed, "stitch final rest distance must be finite and nonnegative");
    const auto previous = remaining.find(key);
    const float progress = previous == remaining.end() ? length(x_[pair[1]] - x_[pair[0]]) : previous->second;
    if (!std::isfinite(progress) || progress < 0.0f) {
      std::ostringstream witness;
      witness << "stitch separation is not finite: particles=" << pair[0] << ',' << pair[1];
      throw std::invalid_argument(witness.str());
    }
    next.push_back(
        {pair[0], pair[1], progress, rest, factor, !folded.empty() && folded[i] != 0});
  }
  auto next_hinges = buildSeamHinges(next, hinges, hinge_folded);
  seams_.swap(next);
  seam_hinges_.swap(next_hinges);
  rebuildSelfExclusions();
  updateSeamStats();
}

// Builds the seam hinges from the authored boundary pairs, never from the flattened stitch order
std::vector<Solver::SeamHinge> Solver::buildSeamHinges(const std::vector<Seam>& seams,
    const std::vector<std::array<int,4>>& hinges, const std::vector<std::uint8_t>& folded) const {
  if (folded.size()!=hinges.size()) throw std::invalid_argument("one fold flag per authored hinge is required");
  std::vector<SeamHinge> result;
  std::map<std::pair<int,int>,int> stitches;
  for (std::size_t i=0;i<seams.size();++i) stitches[std::minmax(seams[i].a,seams[i].b)]=static_cast<int>(i);
  auto stitch=[&](int a,int b) {
    if (a==b) return -1;
    auto found=stitches.find(std::minmax(a,b));
    if (found==stitches.end()) throw std::invalid_argument("authored hinge references an absent stitch");
    return found->second;
  };
  auto rest = [&](int index) { return Vec3{rest_uv_[index][0], rest_uv_[index][1], 0.0f}; };
  std::set<std::array<int,4>> unique;
  for (std::size_t i=0;i<hinges.size();++i) {
    const auto& q=hinges[i];
    for (int v:q) if (v<0 || static_cast<std::size_t>(v)>=x_.size()) throw std::out_of_range("authored hinge particle outside the mesh");
    if (folded[i]>1) throw std::invalid_argument("authored hinge fold flag must be zero or one");
    const auto key=std::min({q,std::array<int,4>{q[2],q[3],q[0],q[1]},
        std::array<int,4>{q[1],q[0],q[3],q[2]},std::array<int,4>{q[3],q[2],q[1],q[0]}});
    if (!unique.insert(key).second) throw std::invalid_argument("duplicate authored hinge");
    auto first=boundary_edges_.find(std::minmax(q[0],q[2])),second=boundary_edges_.find(std::minmax(q[1],q[3]));
    if (first==boundary_edges_.end() || second==boundary_edges_.end())
      throw std::invalid_argument("authored hinge must span one boundary edge on each side");
    int first_stitch=stitch(q[0],q[1]), second_stitch=stitch(q[2],q[3]);
    int face_a=first->second.first,opposite_a=first->second.second;
    int face_b=second->second.first,opposite_b=second->second.second;
    const Vec3 edge_a=rest(q[2])-rest(q[0]),edge_b=rest(q[3])-rest(q[1]);
    const Vec3 side_a=rest(opposite_a)-rest(q[0]),side_b=rest(opposite_b)-rest(q[1]);
    const float area=0.5f*(length(cross(edge_a,side_a))+length(cross(edge_b,side_b)));
    if (area<=1e-12f) throw std::invalid_argument("authored hinge has degenerate material support");
    const float a0=cotangent(edge_a,side_a),a1=cotangent(edge_a*-1.0f,rest(opposite_a)-rest(q[2]));
    const float b0=cotangent(edge_b,side_b),b1=cotangent(edge_b*-1.0f,rest(opposite_b)-rest(q[3]));
    // A folded seam, such as a pocket bag turned under its panel, rests with its second side folded onto the first.
    const float turn=folded[i]?-1.0f:1.0f;
    SeamHinge hinge{{q[0],q[2],opposite_a,q[1],q[3],opposite_b},
        {a1,a0,-(a0+a1),turn*b1,turn*b0,-turn*(b0+b1)},1.0f/area,
        0.5f*(length(edge_a)+length(edge_b)),{face_a,face_b},{first_stitch,second_stitch}};
    // A shared material endpoint is one degree of freedom, including its mass term.
    for (int j=0;j<6;++j) for (int k=0;k<j;++k) if (hinge.v[j]==hinge.v[k]) {
      hinge.k[k]+=hinge.k[j]; hinge.k[j]=0; break;
    }
    result.push_back(hinge);
  }
  std::sort(result.begin(),result.end(),[](const SeamHinge& a,const SeamHinge& b) { return a.v<b.v; });
  return result;
}

std::vector<std::array<int,6>> Solver::seamHingeTopology() const {
  std::vector<std::array<int,6>> result;
  for (const auto& hinge:seam_hinges_) result.push_back(hinge.v);
  return result;
}

std::vector<std::array<int,2>> Solver::seamSupportCounts(const std::vector<std::array<int,4>>& hinges) const {
  std::vector<std::array<int,2>> result;
  result.reserve(hinges.size());
  for (const auto& q : hinges) {
    for (int v : q)
      if (v < 0 || static_cast<std::size_t>(v) >= x_.size())
        throw std::out_of_range("authored hinge particle outside the mesh");
    std::array<int,2> counts{};
    for (int side = 0; side < 2; ++side) {
      const auto found = edge_support_counts_.find(std::minmax(q[side], q[side+2]));
      if (found != edge_support_counts_.end()) counts[side] = found->second;
    }
    result.push_back(counts);
  }
  return result;
}

void Solver::setAttachments(const std::vector<int>& particles, const std::vector<Vec3>& targets,
                            const std::vector<float>& compliance, const std::vector<float>& slack,
                            const std::vector<float>& strength) {
  const auto count = particles.size();
  if (count != targets.size()) throw std::invalid_argument("attachments need one target per particle");
  for (const auto* values : {&compliance, &slack, &strength})
    if (!values->empty() && values->size() != count)
      throw std::invalid_argument("attachment parameter count mismatch");
  requirePoints(targets, "attachment targets must be finite");
  std::vector<Attachment> next;
  std::unordered_set<int> unique;
  std::unordered_map<int, const Attachment*> previous;
  for (const Attachment& attachment : attachments_) previous.emplace(attachment.particle, &attachment);
  for (std::size_t i = 0; i < count; ++i) {
    const int particle = particles[i];
    if (particle < 0 || static_cast<std::size_t>(particle) >= x_.size())
      throw std::out_of_range("attachment references a particle outside the mesh");
    if (!unique.insert(particle).second) throw std::invalid_argument("duplicate attachment particle");
    const float c = compliance.empty() ? 0.0f : compliance[i];
    const float r = slack.empty() ? 0.0f : slack[i];
    const float k = strength.empty() ? 1.0f : strength[i];
    requireNonnegative(c, "attachment compliance must be finite and nonnegative");
    requireNonnegative(r, "attachment slack must be finite and nonnegative");
    requireNonnegative(k, "attachment strength must be within 0..1");
    if (k > 1.0f) throw std::invalid_argument("attachment strength must be within 0..1");
    float remaining = length(x_[particle] - targets[i]);
    const auto old = previous.find(particle);
    if (old != previous.end() && length(old->second->target - targets[i]) == 0.0f &&
        old->second->compliance == c && old->second->slack == r)
      remaining = old->second->remaining;
    next.push_back({particle, targets[i], remaining, c, r, k});
  }
  attachments_.swap(next);
}

void Solver::updateAttachmentTargets(const std::vector<Vec3>& targets) {
  if (targets.size() != attachments_.size()) throw std::invalid_argument("attachment target count mismatch");
  requirePoints(targets, "attachment targets must be finite");
  for (std::size_t i = 0; i < targets.size(); ++i) {
    Attachment& attachment = attachments_[i];
    if (length(targets[i] - attachment.target) > 0.0f)
      attachment.remaining = std::max(attachment.remaining, length(x_[attachment.particle] - targets[i]));
    attachment.target = targets[i];
  }
}

void Solver::setAttachmentStrengths(const std::vector<float>& strength) {
  if (strength.size() != attachments_.size())
    throw std::invalid_argument("attachment strength count mismatch");
  for (float value : strength) {
    requireNonnegative(value, "attachment strength must be within 0..1");
    if (value > 1.0f) throw std::invalid_argument("attachment strength must be within 0..1");
  }
  for (std::size_t i = 0; i < strength.size(); ++i) {
    Attachment& attachment = attachments_[i];
    if (attachment.strength == 0.0f && strength[i] > 0.0f)
      attachment.remaining =
          std::max(attachment.remaining, length(x_[attachment.particle] - attachment.target));
    attachment.strength = strength[i];
  }
}

void Solver::setPinned(const std::vector<int>& particles) {
  for (int particle : particles)
    if (particle < 0 || static_cast<std::size_t>(particle) >= x_.size())
      throw std::out_of_range("pin references a particle outside the mesh");
  w_ = base_w_;
  for (int particle : particles) {
    w_[particle] = 0.0f;
    v_[particle] = Vec3{};
  }
}

void Solver::setPositions(const std::vector<Vec3>& positions) {
  if (positions.size() != x_.size()) throw std::invalid_argument("position count does not match the cloth");
  requirePoints(positions, "cloth positions must be finite");
  x_ = positions;
  previous_ = positions;
  std::fill(v_.begin(), v_.end(), Vec3{});
  for (Seam& seam : seams_) seam.remaining = length(x_[seam.b] - x_[seam.a]);
  for (Attachment& attachment : attachments_)
    attachment.remaining = length(x_[attachment.particle] - attachment.target);
  stats_ = SolverStats{};
  updateSeamStats();
}

void Solver::setVelocities(const std::vector<Vec3>& velocities) {
  if (velocities.size() != x_.size()) throw std::invalid_argument("velocity count does not match the cloth");
  requirePoints(velocities, "cloth velocities must be finite");
  v_ = velocities;
  for (std::size_t i = 0; i < v_.size(); ++i)
    if (w_[i] == 0.0f) v_[i] = Vec3{};
}

void Solver::editPositions(const std::vector<Vec3>& positions, const std::vector<Vec3>& velocities) {
  if (positions.size() != x_.size() || velocities.size() != v_.size())
    throw std::invalid_argument("particle edit count does not match the cloth");
  requirePoints(positions, "edited positions must be finite");
  requirePoints(velocities, "edited velocities must be finite");
  x_ = positions;
  previous_ = positions;
  v_ = velocities;
  for (std::size_t i = 0; i < v_.size(); ++i)
    if (w_[i] == 0.0f) v_[i] = Vec3{};
  updateSeamStats();
}

void Solver::validateSettings() const {
  if (!finite(settings_.gravity)) throw std::invalid_argument("gravity must be finite");
  if (settings_.substeps < 1 || settings_.substeps > 1024)
    throw std::invalid_argument("substeps must be within 1..1024");
  if (settings_.membrane_iterations < 1 || settings_.membrane_iterations > 64)
    throw std::invalid_argument("membrane_iterations must be within 1..64");
  requireNonnegative(settings_.stiffness_damping, "stiffness_damping must be finite and nonnegative");
  if (!std::isfinite(settings_.sew_stiffness) || !(settings_.sew_stiffness > 0.0f))
    throw std::invalid_argument("sew_stiffness must be finite and positive");
  if (settings_.collision_threads < 1 || settings_.collision_threads > 64)
    throw std::invalid_argument("collision_threads must be within 1..64");

  for (float value :
       {settings_.damping, settings_.stretch_compliance, settings_.bending_stiffness, settings_.thickness,
        settings_.friction_static, settings_.friction_kinetic, settings_.sew_speed, settings_.sew_rest,
        settings_.attach_speed, settings_.self_thickness})
    requireNonnegative(value, "solver settings must be finite and nonnegative");
}

// Advances the cloth by dt in small substeps, after Macklin et al., Small Steps in Physics Simulation, SCA 2019
void Solver::step(float dt) {
  validateSettings();
  if (!std::isfinite(dt) || !(dt > 0.0f))
    throw std::invalid_argument("time step must be finite and positive");
  const float h = dt / static_cast<float>(settings_.substeps);
  if (!(h * h > 0.0f) || !std::isfinite(h * h) || !std::isfinite(1.0f / (h * h)))
    throw std::invalid_argument("time step is outside the supported numeric range");
  const auto saved_x = x_, saved_v = v_;
  const auto saved_seams = seams_;
  const auto saved_attachments = attachments_;
  const auto saved_stats = stats_;
  const auto saved_heat = steam_heat_;
  stats_.profile = {};
  const auto step_start = settings_.profile_contacts ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  stats_.body_contacts = 0;
  stats_.continuous_hits = 0;
  stats_.self_contacts = 0;
  stats_.self_continuous_hits = 0;
  try {
    for (int s = 0; s < settings_.substeps; ++s) substep(h);
    updateSeamStats();
    if (settings_.profile_contacts) stats_.profile.step_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - step_start).count();
    if (!std::isfinite(stats_.stretch_error_max) || !std::isfinite(stats_.material_edge_error_max) ||
        !std::isfinite(stats_.seam_gap_max) || !std::isfinite(stats_.seam_target_error_max) ||
        !std::isfinite(stats_.attachment_error_max))
      throw std::runtime_error("garment solver overflow; reduce forces or step size");
  } catch (...) {
    x_ = saved_x;
    previous_ = saved_x;
    v_ = saved_v;
    steam_heat_ = saved_heat;
    seams_ = saved_seams;
    attachments_ = saved_attachments;
    stats_ = saved_stats;
    throw;
  }
}

void Solver::substep(float h) {
  cloth_contacts_.clear();
  std::fill(contact_correction_.begin(), contact_correction_.end(), Vec3{});
  for (std::size_t i = 0; i < x_.size(); ++i) {
    previous_[i] = x_[i];
    if (w_[i] <= 0.0f) {
      v_[i] = {};
      continue;
    }
    v_[i] = v_[i] + settings_.gravity * h;
    x_[i] = x_[i] + v_[i] * h;
  }
  {
  ProfileScope material_time(settings_.profile_contacts, stats_.profile.material_ms);
  if (membranes_.empty())
    solveStretch(h);
  else
    solveMembranes(h);
  solveBending(h);
  solveSeams(h);
  solveAttachments(h);
  }
  std::fill(contact_correction_.begin(), contact_correction_.end(), Vec3{});
  if (settings_.self_collision) {
    solveClothContacts();
  }
  solveCollisions();
  if (settings_.self_collision) {
    closeStitchRoundoff();
    resolveRigidImpacts();
  }
  ProfileScope velocity_time(settings_.profile_contacts, stats_.profile.velocity_ms);
  const bool damp_strain = !membranes_.empty() && settings_.stiffness_damping > 0.0f;
  const float keep = std::exp(-settings_.damping * h);
  for (std::size_t i = 0; i < x_.size(); ++i) {
    Vec3 velocity = (x_[i] - previous_[i] - contact_correction_[i]) * (1.0f / h);
    const auto& contact = body_contacts_[i];
    if (contact.count) {
      const Vec3 n0 = contact.normals[0];
      const Vec3 n1 = contact.count == 2 ? contact.normals[1] : n0;
      if (dot(velocity, n0) < 0.0f || dot(velocity, n1) < 0.0f) {
        const Vec3 p0 = velocity - n0 * std::min(0.0f, dot(velocity, n0));
        const Vec3 p1 = velocity - n1 * std::min(0.0f, dot(velocity, n1));
        if (dot(p0, n1) >= 0.0f)
          velocity = p0;
        else if (dot(p1, n0) >= 0.0f)
          velocity = p1;
        else {
          const Vec3 tangent = cross(n0, n1);
          const float norm2 = dot(tangent, tangent);
          velocity = norm2 > 1.0e-12f ? tangent * (dot(velocity, tangent) / norm2) : p0;
        }
      }
    }
    v_[i] = damp_strain ? velocity : velocity * keep;
  }
  if (damp_strain) {
    dampStrainRate(h);
    for (Vec3& velocity : v_) velocity = velocity * keep;
  }
  projectContactVelocities();
  requirePoints(x_, "cloth constraint solve produced non-finite positions");
  requirePoints(v_, "cloth constraint solve produced non-finite velocities");
  for (float& heat : steam_heat_) heat *= std::exp(-2.0f * h);
  stats_.elapsed += h;
}

// Fabric strain-rate damping after Macklin et al. 2016 eq. 26, applied to velocities after the position solve
void Solver::dampStrainRate(float h) {
  // A stretch, shear or compression rate C' = J v loses gamma / (1 + gamma) of itself per substep, gamma = beta / h.
  // Rigid motion and bending have no strain rate and are unaffected.
  const float gamma = settings_.stiffness_damping / h;
  const float fraction = gamma / (1.0f + gamma);
  auto column = [&](const std::array<int, 3>& v, const std::array<float, 3>& c) {
    return x_[v[0]] * c[0] + x_[v[1]] * c[1] + x_[v[2]] * c[2];
  };
  for (const Membrane& m : membranes_) {
    const Vec3 fu = column(m.v, m.warp), fv = column(m.v, m.weft);
    const float lu = length(fu), lv = length(fv);
    if (lu < 1.0e-9f || lv < 1.0e-9f) continue;
    const Vec3 nu = fu * (1.0f / lu), nv = fv * (1.0f / lv);
    const float cosine = dot(nu, nv);
    const Vec3 gu = (nv - nu * cosine) * (1.0f / lu), gv = (nu - nv * cosine) * (1.0f / lv);
    const std::array<std::array<Vec3, 3>, 3> rows{
        {{nu * m.warp[0], nu * m.warp[1], nu * m.warp[2]},
         {nv * m.weft[0], nv * m.weft[1], nv * m.weft[2]},
         {gu * m.warp[0] + gv * m.weft[0], gu * m.warp[1] + gv * m.weft[1],
          gu * m.warp[2] + gv * m.weft[2]}}};
    for (const auto& gradient : rows) {
      float rate = 0.0f, weight = 0.0f;
      for (int k = 0; k < 3; ++k) {
        rate += dot(gradient[k], v_[m.v[k]]);
        weight += w_[m.v[k]] * dot(gradient[k], gradient[k]);
      }
      if (!(weight > 0.0f)) continue;
      const float impulse = -fraction * rate / weight;
      for (int k = 0; k < 3; ++k) v_[m.v[k]] = v_[m.v[k]] + gradient[k] * (impulse * w_[m.v[k]]);
    }
  }
}

void Solver::solveStretch(float h) {
  const float compliance = settings_.stretch_compliance / (h * h);
  for (const Stretch& c : stretch_) {
    const float wa = w_[c.a], wb = w_[c.b];
    const float weight = wa + wb;
    if (weight <= 0.0f) continue;
    const Vec3 d = x_[c.b] - x_[c.a];
    const float distance = length(d);
    if (distance < 1.0e-9f) continue;
    const Vec3 n = d * (1.0f / distance);
    const float lambda = -(distance - c.rest) / (weight + compliance);
    x_[c.a] = x_[c.a] - n * (wa * lambda);
    x_[c.b] = x_[c.b] + n * (wb * lambda);
  }
}

// Strain constraints on each triangle's warp, weft and shear, after Muller et al., SCA 2014
void Solver::solveMembranes(float h) {
  // Each has compliance 1 / (stiffness * rest area), so the fabric does not depend on mesh density. A triangle's
  // three are projected together as one linear system, so stiff warp and weft do not absorb shear corrections.
  const double inverse_h2 = 1.0 / (static_cast<double>(h) * h);
  auto column = [&](const std::array<int, 3>& v, const std::array<float, 3>& c) {
    return x_[v[0]] * c[0] + x_[v[1]] * c[1] + x_[v[2]] * c[2];
  };
  std::fill(membrane_lambda_.begin(), membrane_lambda_.end(), std::array<float, 3>{0.0f, 0.0f, 0.0f});
  for (int pass = 0; pass < settings_.membrane_iterations; ++pass)
    for (std::size_t t = 0; t < membranes_.size(); ++t) {
      const Membrane& m = membranes_[t];
      if (w_[m.v[0]] == 0.0f && w_[m.v[1]] == 0.0f && w_[m.v[2]] == 0.0f) continue;
      auto& accumulated = membrane_lambda_[t];
      const Fabric& fabric = fabrics_[m.fabric];
      auto reject = [&](const char* reason) {
        std::ostringstream witness;
        witness.precision(17);
        witness << "garment membrane numerical failure: {\"stage\":\"MEMBRANE\",\"reason\":\"" << reason
                << "\",\"iteration\":" << pass << ",\"triangle\":" << t
                << ",\"particles\":[" << m.v[0] << ',' << m.v[1] << ',' << m.v[2]
                << "],\"material_area_m2\":" << m.area << '}';
        throw std::runtime_error(witness.str());
      };
      const Vec3 fu = column(m.v, m.warp), fv = column(m.v, m.weft);
      if (!finite(fu) || !finite(fv) || !std::isfinite(dot(fu, fu)) || !std::isfinite(dot(fv, fv)))
        reject("deformation exceeds the supported numeric range");
      const float lu = length(fu), lv = length(fv);
      if (lu < 1.0e-9f || lv < 1.0e-9f) continue;
      const Vec3 nu = fu * (1.0f / lu), nv = fv * (1.0f / lv);
      const float cosine = dot(nu, nv);
      const Vec3 gu = (nv - nu * cosine) * (1.0f / lu), gv = (nu - nv * cosine) * (1.0f / lv);

      std::array<std::array<Vec3, 3>, 3> gradient;
      std::array<float, 3> value;
      std::array<double, 3> compliance;
      std::array<int, 3> slot;
      int rows = 0;
      auto add = [&](int type, float stiffness, float c, const std::array<Vec3, 3>& g) {
        if (!(stiffness > 0.0f)) return;
        if (std::isinf(stiffness)) {
          bool movable = false;
          for (int k = 0; k < 3; ++k)
            movable |= w_[m.v[k]] > 0.0f && (g[k].x != 0.0f || g[k].y != 0.0f || g[k].z != 0.0f);
          if (!movable) {
            if (c != 0.0f) reject("hard constraint has no movable gradient");
            return;
          }
        }
        gradient[rows] = g;
        value[rows] = c;
        compliance[rows] = std::isinf(stiffness) ? 0.0f : inverse_h2 / (static_cast<double>(stiffness) * m.area);
        slot[rows] = type;
        ++rows;
      };
      add(0, fabric.warp_stiffness, lu - 1.0f, {nu * m.warp[0], nu * m.warp[1], nu * m.warp[2]});
      add(1, fabric.weft_stiffness, lv - 1.0f, {nv * m.weft[0], nv * m.weft[1], nv * m.weft[2]});
      add(2, fabric.shear_stiffness, cosine,
          {gu * m.warp[0] + gv * m.weft[0], gu * m.warp[1] + gv * m.weft[1],
           gu * m.warp[2] + gv * m.weft[2]});
      if (rows == 0) continue;

      // Factor the augmented weighted Jacobian B^T = Q R, with B containing
      // J sqrt(W) and sqrt(compliance). Forming J W J^T loses small compliance
      // terms on thin triangles. Householder QR retains them without squaring
      // the Jacobian's condition number. R^T y = rhs and R lambda = y solve
      // the same XPBD block. The physical correction is sqrt(W) Q y, avoiding
      // cancellation between large, opposing constraint multipliers.
      double qr[12][3] = {}, reflectors[3][12] = {};
      std::array<double, 3> rhs{}, lambda{}, root_weight{};
      for (int k = 0; k < 3; ++k) root_weight[k] = std::sqrt(static_cast<double>(w_[m.v[k]]));
      for (int r = 0; r < rows; ++r) {
        rhs[r] = -value[r] - compliance[r] * accumulated[slot[r]];
        for (int k = 0; k < 3; ++k) {
          qr[3*k][r] = root_weight[k] * gradient[r][k].x;
          qr[3*k+1][r] = root_weight[k] * gradient[r][k].y;
          qr[3*k+2][r] = root_weight[k] * gradient[r][k].z;
        }
        qr[9+r][r] = std::sqrt(compliance[r]);
        if (!std::isfinite(rhs[r])) reject("constraint system is non-finite");
        for (int k = 0; k < 12; ++k)
          if (!std::isfinite(qr[k][r])) reject("constraint Jacobian is non-finite");
      }
      for (int col = 0; col < rows; ++col) {
        // Finite float Jacobians/masses and supported h bound these double
        // squared norms far below overflow and above underflow.
        double original_norm2 = 0.0, remaining_norm2 = 0.0;
        for (int k = 0; k < 12; ++k) original_norm2 += qr[k][col] * qr[k][col];
        for (int k = col; k < 12; ++k) remaining_norm2 += qr[k][col] * qr[k][col];
        // Hard rows have no regularization to absorb uncertainty in the stored
        // float Jacobian. Compliant rows retain their double-factor precision.
        const double rank_bound = 16.0 * (compliance[col] == 0.0
            ? std::numeric_limits<float>::epsilon() : std::numeric_limits<double>::epsilon());
        if (remaining_norm2 <= rank_bound * rank_bound * original_norm2) {
          reject("constraint Jacobian is rank-deficient at supported precision");
        }
        const double diagonal = -std::copysign(std::sqrt(remaining_norm2), qr[col][col]);
        double reflector_norm2 = 0.0;
        for (int k = col; k < 12; ++k) {
          reflectors[col][k] = qr[k][col] - (k == col ? diagonal : 0.0);
          reflector_norm2 += reflectors[col][k] * reflectors[col][k];
        }
        const double inverse_norm = 1.0 / std::sqrt(reflector_norm2);
        for (int k = col; k < 12; ++k) reflectors[col][k] *= inverse_norm;
        for (int c = col + 1; c < rows; ++c) {
          double projection = 0.0;
          for (int k = col; k < 12; ++k) projection += reflectors[col][k] * qr[k][c];
          for (int k = col; k < 12; ++k) qr[k][c] -= 2.0 * reflectors[col][k] * projection;
        }
        qr[col][col] = diagonal;
      }
      std::array<double, 12> correction{};

      // Solve the lower-triangular R^T system, then the upper-triangular R.
      for (int r = 0; r < rows; ++r) {
        double value = rhs[r];
        for (int c = 0; c < r; ++c) value -= qr[c][r] * correction[c];
        correction[r] = value / qr[r][r];
      }
      for (int r = rows - 1; r >= 0; --r) {
        double value = correction[r];
        for (int c = r + 1; c < rows; ++c) value -= qr[r][c] * lambda[c];
        lambda[r] = value / qr[r][r];
      }
      for (int r = rows - 1; r >= 0; --r) {
        double projection = 0.0;
        for (int k = r; k < 12; ++k) projection += reflectors[r][k] * correction[k];
        for (int k = r; k < 12; ++k) correction[k] -= 2.0 * reflectors[r][k] * projection;
      }
      for (int k = 0; k < 9; ++k) correction[k] *= root_weight[k/3];
      for (int r = 0; r < rows; ++r) {
        if (!std::isfinite(lambda[r])) reject("constraint multiplier is non-finite");
        accumulated[slot[r]] += lambda[r];
        if (!std::isfinite(accumulated[slot[r]])) reject("accumulated multiplier exceeds the supported numeric range");
      }
      std::array<Vec3, 3> proposed;
      for (int k = 0; k < 3; ++k) {
        const Vec3& point = x_[m.v[k]];
        proposed[k] = {static_cast<float>(point.x + correction[3*k]),
                       static_cast<float>(point.y + correction[3*k+1]),
                       static_cast<float>(point.z + correction[3*k+2])};
        if (!finite(proposed[k]) || !std::isfinite(dot(proposed[k], proposed[k])))
          reject("constraint position exceeds the supported numeric range");
      }
      // A hard row cannot accept a Newton proposal that increases its actual
      // nonlinear residual. Near-parallel strain columns can otherwise produce
      // a large finite jump even when the linear block is solved accurately.
      double hard_before2 = 0.0;
      bool hard = false;
      for (int r = 0; r < rows; ++r) if (compliance[r] == 0.0) {
        hard = true;
        hard_before2 += static_cast<double>(value[r]) * value[r];
      }
      if (hard) {
        const Vec3 next_u = proposed[0]*m.warp[0] + proposed[1]*m.warp[1] + proposed[2]*m.warp[2];
        const Vec3 next_v = proposed[0]*m.weft[0] + proposed[1]*m.weft[1] + proposed[2]*m.weft[2];
        const float next_lu = length(next_u), next_lv = length(next_v);
        if (!std::isfinite(next_lu) || !std::isfinite(next_lv)) reject("hard projection deformation is non-finite");
        const float next_cosine = next_lu > 0.0f && next_lv > 0.0f
            ? dot(next_u*(1.0f/next_lu), next_v*(1.0f/next_lv)) : 0.0f;
        const std::array<float, 3> next_value{next_lu-1.0f, next_lv-1.0f, next_cosine};
        double hard_after2 = 0.0;
        for (int r = 0; r < rows; ++r) if (compliance[r] == 0.0)
          hard_after2 += static_cast<double>(next_value[slot[r]]) * next_value[slot[r]];
        const double before = std::sqrt(hard_before2), after = std::sqrt(hard_after2);
        const double roundoff = 32.0 * std::numeric_limits<float>::epsilon() * (1.0 + before);
        if (!std::isfinite(after) || after > before + roundoff)
          reject("hard projection increases constraint residual");
      }
      for (int k = 0; k < 3; ++k) x_[m.v[k]] = proposed[k];
    }
}

float Solver::bendingStiffness(const Bending& bending) const {
  return faceBendingStiffness(bending.faces[0], bending.faces[1]);
}

float Solver::faceBendingStiffness(int first, int second) const {
  // Transient local flattening pressure follows the material hinge's flat rest
  // shape; it cools without modifying the assigned fabric or world placement.
  const float base = membranes_.empty() ? settings_.bending_stiffness
                                        : 0.5f * (fabrics_[membranes_[first].fabric].bending_stiffness +
                                                  fabrics_[membranes_[second].fabric].bending_stiffness);
  const float heat = 0.5f * (steam_heat_[first] + steam_heat_[second]);
  return base + 40.0f * heat * std::max(base, 3.0e-4f);
}

void Solver::solveBending(float h) {
  const bool per_fabric = !membranes_.empty();
  if (!per_fabric && !(settings_.bending_stiffness > 0.0f)) return;
  for (const Bending& c : bending_) {
    const float stiffness = bendingStiffness(c);
    if (!(stiffness > 0.0f)) continue;
    Vec3 k{};
    float denominator = 0.0f;
    for (int j = 0; j < 4; ++j) {
      k = k + x_[c.v[j]] * c.k[j];
      denominator += w_[c.v[j]] * c.k[j] * c.k[j];
    }
    denominator += 1.0f / (stiffness * c.weight * h * h);
    if (denominator <= 0.0f) continue;
    const Vec3 lambda = k * (-1.0f / denominator);
    for (int j = 0; j < 4; ++j) x_[c.v[j]] = x_[c.v[j]] + lambda * (w_[c.v[j]] * c.k[j]);
  }
  // Seam hinges engage once both stitches have finished reeling in, so sewing
  // alone sets the closing speed; then none while either stitch is open by more
  // than half the edge, fully from a tenth.
  auto reeled = [&](int index) {
    if (index < 0) return true;
    const Seam& seam = seams_[index];
    const float closed = seam.rest_length < 0.0f ? settings_.sew_rest : seam.rest_length;
    return seam.strength > 0.0f && seam.remaining <= closed + 1.0e-6f;
  };
  for (const SeamHinge& c : seam_hinges_) {
    if (!reeled(c.stitches[0]) || !reeled(c.stitches[1])) continue;
    const float gap = std::max(length(x_[c.v[3]] - x_[c.v[0]]), length(x_[c.v[4]] - x_[c.v[1]]));
    const float closure = std::clamp((0.5f * c.edge - gap) / (0.4f * c.edge), 0.0f, 1.0f);
    const float stiffness = closure * faceBendingStiffness(c.faces[0], c.faces[1]);
    if (!(stiffness > 0.0f)) continue;
    Vec3 k{};
    float denominator = 0.0f;
    for (int j = 0; j < 6; ++j) {
      k = k + x_[c.v[j]] * c.k[j];
      denominator += w_[c.v[j]] * c.k[j] * c.k[j];
    }
    denominator += 1.0f / (stiffness * c.weight * h * h);
    if (denominator <= 0.0f) continue;
    const Vec3 lambda = k * (-1.0f / denominator);
    for (int j = 0; j < 6; ++j) x_[c.v[j]] = x_[c.v[j]] + lambda * (w_[c.v[j]] * c.k[j]);
  }
}

void Solver::solveSeams(float h) {
  for (Seam& seam : seams_) {
    if (seam.strength == 0.0f) continue;
    const float closed = seam.rest_length < 0.0f ? settings_.sew_rest : seam.rest_length;
    const float approach = settings_.sew_speed * h;
    seam.remaining += std::clamp(closed - seam.remaining, -approach, approach);
    const float target = seam.remaining;
    const float wa = w_[seam.a], wb = w_[seam.b];
    if (wa + wb <= 0.0f) continue;
    const Vec3 d = x_[seam.b] - x_[seam.a];
    const float distance = length(d);
    if (distance < 1.0e-9f || std::fabs(distance - target) < 1.0e-9f) continue;
    const Vec3 n = d * (1.0f / distance);
    const float compliance = 1.0f / (settings_.sew_stiffness * seam.strength);
    const float lambda = -(distance - target) / (wa + wb + compliance / (h * h));
    x_[seam.a] = x_[seam.a] - n * (wa * lambda);
    x_[seam.b] = x_[seam.b] + n * (wb * lambda);
  }
}

void Solver::solveAttachments(float h) {
  for (Attachment& attachment : attachments_) {
    if (w_[attachment.particle] <= 0.0f || attachment.strength == 0.0f) continue;
    attachment.remaining = std::max(attachment.slack, attachment.remaining - settings_.attach_speed * h);
    const float target = attachment.remaining;
    const Vec3 d = x_[attachment.particle] - attachment.target;
    const float distance = length(d);
    if (distance <= target || distance < 1.0e-9f) continue;
    const float weight = w_[attachment.particle];
    const float correction = (distance - target) * weight / (weight + attachment.compliance / (h * h));
    x_[attachment.particle] = x_[attachment.particle] - d * (attachment.strength * correction / distance);
  }
}

void Solver::rebuildSelfExclusions() {
  self_exclusion_radius_ = 2.0f * settings_.self_thickness;
  self_rest_distances_.assign(x_.size(), {});
  material_components_.resize(x_.size());
  std::iota(material_components_.begin(), material_components_.end(), 0);
  auto material_root = [&](int i) {
    while (material_components_[i] != i) {
      material_components_[i] = material_components_[material_components_[i]];
      i = material_components_[i];
    }
    return i;
  };
  for (const auto& edge : stretch_) material_components_[material_root(edge.b)] = material_root(edge.a);
  for (std::size_t i = 0; i < x_.size(); ++i) material_components_[i] = material_root(static_cast<int>(i));

  folded_seam_partners_.assign(x_.size(), {});
  stitched_partners_.assign(x_.size(), {});
  // Flat stitches are ordinary topological welds for self-contact. Folded
  // stitches remain separate neighborhoods; their exact stitched vertices are
  // handled at the closest-point feature instead of excluding whole incident
  // triangles.
  for (const Seam& seam : seams_)
    if (seam.strength > 0.0f) {
      stitched_partners_[seam.a].insert(seam.b);
      stitched_partners_[seam.b].insert(seam.a);
      if (seam.folded) {
        folded_seam_partners_[seam.a].insert(seam.b);
        folded_seam_partners_[seam.b].insert(seam.a);
      }
    }
  std::vector<std::vector<std::pair<int, float>>> graph(x_.size());
  for (const Stretch& edge : stretch_) {
    graph[edge.a].push_back({edge.b, edge.rest});
    graph[edge.b].push_back({edge.a, edge.rest});
  }
  for (const Seam& seam : seams_)
    if (seam.strength > 0.0f && !seam.folded) {
      const float rest = seam.rest_length < 0.0f ? settings_.sew_rest : seam.rest_length;
      graph[seam.a].push_back({seam.b, rest});
      graph[seam.b].push_back({seam.a, rest});
    }
  for (std::size_t i = 0; i < x_.size(); ++i) {
    std::vector<float> distance(x_.size(), std::numeric_limits<float>::infinity());
    using Item = std::pair<float, int>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> pending;
    distance[i] = 0.0f;
    pending.push({0.0f, static_cast<int>(i)});
    while (!pending.empty()) {
      const auto current = pending.top();
      pending.pop();
      if (current.first > distance[current.second]) continue;
      self_rest_distances_[i][current.second] = current.first;
      for (const auto& edge : graph[current.second]) {
        const float candidate = current.first + edge.second;
        if (candidate <= self_exclusion_radius_ && candidate < distance[edge.first]) {
          distance[edge.first] = candidate;
          pending.push({candidate, edge.first});
        }
      }
    }
  }
}

bool Solver::isFoldedPartnerVertexContact(int particle, const std::array<int, 3>& triangle,
                                          BodyMesh::Feature feature) const {
  if (particle < 0 || static_cast<std::size_t>(particle) >= folded_seam_partners_.size()) return false;
  const auto& partners = folded_seam_partners_[particle];
  if (partners.empty()) return false;
  int vertex = -1;
  switch (feature) {
    case BodyMesh::Feature::Vertex0:
      vertex = triangle[0];
      break;
    case BodyMesh::Feature::Vertex1:
      vertex = triangle[1];
      break;
    case BodyMesh::Feature::Vertex2:
      vertex = triangle[2];
      break;
    default:
      return false;
  }
  return partners.count(vertex) != 0 && length(x_[particle] - x_[vertex]) < 1.e-6f;
}

void Solver::solveCollisions() {
  ProfileScope body_time(settings_.profile_contacts, stats_.profile.body_ms);
  for (auto& contact : body_contacts_) contact.count = 0;
  if (body_.empty()) return;
  const float thickness = std::max(settings_.thickness, 0.0f);
  // A one-sided solid must recover interior particles at any depth. The BVH
  // still prunes using its current nearest hit; a finite radius misses them.
  const float search = settings_.body_two_sided ? thickness : std::numeric_limits<float>::infinity();
  const int workers =
      std::max(1, std::min(settings_.collision_threads,
                           static_cast<int>(std::max(1u, std::thread::hardware_concurrency()))));
  std::vector<std::array<int, 2>> totals(workers);
  contactBatches(static_cast<int>(x_.size()), workers, [&](int begin, int end, int worker) {
    int contacts = 0, continuous_hits = 0;
    for (int particle = begin; particle < end; ++particle) {
      const auto i = static_cast<std::size_t>(particle);
      if (w_[i] <= 0.0f) continue;
      const Vec3 before = x_[i];
      Vec3 normal{};
      float normal_push = 0.0f;
      bool contact = false;
      BodyMesh::Hit hit;
      auto record = [&](const Vec3& from) {
        const int index = body_contacts_[i].count++;
        body_contacts_[i].normals[index] = normal;
        body_contacts_[i].points[index] = hit.point;
        const Vec3 correction = x_[i] - from;
        const Vec3 relative = from - previous_[i] - contact_correction_[i];
        const float approach = std::max(0.0f, -dot(relative, normal));
        const float push = std::max(0.0f, dot(correction, normal));
        const float stopped = std::min(push, approach);
        normal_push += stopped;
        // Retain the part that stops approach. Initial penetration and feature
        // relocation must not create velocity or a friction impulse.
        contact_correction_[i] = contact_correction_[i] + correction - normal * stopped;
      };
      if (body_.segment(previous_[i], x_[i], hit) &&
          (settings_.body_two_sided || dot(previous_[i] - hit.point, hit.normal) >= -0.5f * thickness)) {
        if (settings_.body_two_sided && dot(previous_[i] - hit.point, hit.normal) < 0.0f)
          hit.normal = hit.normal * -1.0f;
        const Vec3 remaining = x_[i] - hit.point;
        x_[i] = hit.point + remaining - hit.normal * dot(remaining, hit.normal) + hit.normal * thickness;
        normal = hit.normal;
        contact = true;
        record(before);
        ++continuous_hits;
      }
      const bool nearby = body_.closest(x_[i], search, hit);
      if (nearby) {
        const Vec3 before_closest = x_[i];
        const float signed_distance = dot(x_[i] - hit.point, hit.normal);
        if (!settings_.body_two_sided && signed_distance < 0.0f) {
          x_[i] = hit.point + hit.normal * thickness;
          normal = hit.normal;
          contact = true;
          record(before_closest);
        } else if (hit.distance < thickness) {
          normal = hit.distance > 1.0e-9f ? (x_[i] - hit.point) * (1.0f / hit.distance) : hit.normal;
          x_[i] = hit.point + normal * thickness;
          contact = true;
          record(before_closest);
        }
      }
      if (!contact && nearby && hit.distance <= thickness + 1.0e-5f) {
        normal = hit.distance > 1.0e-9f ? (x_[i] - hit.point) * (1.0f / hit.distance) : hit.normal;
        const int index = body_contacts_[i].count++;
        body_contacts_[i].normals[index] = normal;
        body_contacts_[i].points[index] = hit.point;
        contact = true;
      }
      if (!contact) continue;
      ++contacts;
      const float depth = normal_push;
      const Vec3 moved = x_[i] - previous_[i] - contact_correction_[i];
      const Vec3 tangential = moved - normal * dot(moved, normal);
      const float slide = length(tangential);
      if (slide <= 0.0f) continue;
      // Static and kinetic friction as position corrections, after Macklin et al., SIGGRAPH 2014.
      if (slide < settings_.friction_static * depth) {
        x_[i] = x_[i] - tangential;
      } else {
        x_[i] = x_[i] - tangential * std::min(settings_.friction_kinetic * depth / slide, 1.0f);
      }
    }
    totals[worker] = {contacts, continuous_hits};
  });
  for (const auto& total : totals) {
    stats_.body_contacts += total[0];
    stats_.continuous_hits += total[1];
  }
}

void Solver::updateSeamStats() {
  float total = 0.0f, largest = 0.0f;
  float total_target_error = 0.0f, largest_target_error = 0.0f;
  int active = 0;
  for (const Seam& seam : seams_) {
    if (seam.strength == 0.0f) continue;
    ++active;
    const float gap = length(x_[seam.b] - x_[seam.a]);
    const float closed = seam.rest_length < 0.0f ? settings_.sew_rest : seam.rest_length;
    const float target_error = std::fabs(gap - closed);
    total += gap;
    largest = std::max(largest, gap);
    total_target_error += target_error;
    largest_target_error = std::max(largest_target_error, target_error);
  }
  stats_.seam_gap_mean = active == 0 ? 0.0f : total / static_cast<float>(active);
  stats_.seam_gap_max = largest;
  stats_.seam_target_error_mean = active == 0 ? 0.0f : total_target_error / static_cast<float>(active);
  stats_.seam_target_error_max = largest_target_error;
  stats_.attachment_error_max = 0.0f;
  for (const Attachment& a : attachments_)
    if (a.strength > 0.0f)
      stats_.attachment_error_max =
          std::max(stats_.attachment_error_max, std::max(0.0f, length(x_[a.particle] - a.target) - a.slack));
  stats_.material_edge_error_max = 0.0f;
  stats_.material_edge_a = -1;
  stats_.material_edge_b = -1;
  stats_.material_edge_rest = 0.0f;
  stats_.material_edge_current = 0.0f;
  for (const Stretch& edge : stretch_) {
    const float current = length(x_[edge.b] - x_[edge.a]);
    const float error = std::fabs(current / edge.rest - 1.0f);
    if (error > stats_.material_edge_error_max) {
      stats_.material_edge_error_max = error;
      stats_.material_edge_a = edge.a;
      stats_.material_edge_b = edge.b;
      stats_.material_edge_rest = edge.rest;
      stats_.material_edge_current = current;
    }
  }
  stats_.stretch_error_max = 0.0f;
  const bool treated = usesFabrics() && std::any_of(steam_scales_.begin(), steam_scales_.end(),
                                                    [](const std::array<float, 2>& scale) {
                                                      return scale[0] != 1.0f || scale[1] != 1.0f;
                                                    });
  if (treated) {
    for (const Membrane& m : membranes_) {
      Vec3 warp{}, weft{};
      for (int k = 0; k < 3; ++k) {
        warp = warp + x_[m.v[k]] * m.warp[k];
        weft = weft + x_[m.v[k]] * m.weft[k];
      }
      stats_.stretch_error_max = std::max(
          stats_.stretch_error_max, std::max(std::fabs(length(warp) - 1.0f), std::fabs(length(weft) - 1.0f)));
    }
  } else {
    stats_.stretch_error_max = stats_.material_edge_error_max;
  }
}

}  // namespace garment
