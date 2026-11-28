#include "garment_solver.h"
#include "garment_ccd.h"
#include "garment_contact_workers.h"
#include "garment_math.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <vector>

namespace garment {
using namespace detail;

void Solver::contactBatches(int size, int count, const std::function<void(int, int, int)>& task) {
  if (count <= 1) {
    task(0, size, 0);
    return;
  }
  if (active_worker_count_ != count) {
    contact_workers_ = std::make_unique<ContactWorkers>(count);
    active_worker_count_ = count;
  }
  contact_workers_->run(size, task);
}

void BodyMesh::queryBox(const Vec3& low, const Vec3& high, std::vector<int>& triangles) const {
  triangles.clear();
  if (nodes_.empty()) return;
  int stack[128], count = 0;
  stack[count++] = 0;
  while (count) {
    const auto& node = nodes_[stack[--count]];
    if (node.lo.x > high.x || node.lo.y > high.y || node.lo.z > high.z || node.hi.x < low.x ||
        node.hi.y < low.y || node.hi.z < low.z)
      continue;
    if (node.left < 0) {
      for (int i = node.first; i < node.first + node.count; ++i) triangles.push_back(order_[i]);
    } else {
      if (count + 2 > 128) throw std::runtime_error("cloth BVH is too deep");
      stack[count++] = node.right;
      stack[count++] = node.left;
    }
  }
}
float Solver::restDistance(int a, int b) const {
  const auto found = self_rest_distances_[a].find(b);
  return found == self_rest_distances_[a].end() ? std::numeric_limits<float>::infinity() : found->second;
}
bool Solver::excludedVertexContact(int particle, const std::array<int, 3>& tri,
                                   const std::array<float, 3>& bary, bool continuous) const {
  for (int i : tri)
    if (i == particle) return true;
  std::array<float, 2> point{};
  for (int j = 0; j < 3; ++j)
    for (int k = 0; k < 2; ++k) point[k] += bary[j] * rest_uv_[tri[j]][k];
  if (material_components_[particle] == material_components_[tri[0]]) {
    const float u = point[0] - rest_uv_[particle][0], v = point[1] - rest_uv_[particle][1];
    return u * u + v * v <= self_exclusion_radius_ * self_exclusion_radius_;
  }
  for (int j = 0; j < 3; ++j) {
    const float u = point[0] - rest_uv_[tri[j]][0], v = point[1] - rest_uv_[tri[j]][1];
    if (restDistance(particle, tri[j]) + std::sqrt(u * u + v * v) <=
        (continuous ? 1.e-7f : self_exclusion_radius_)) {
      if (!continuous) return true;
      Vec3 point{};
      for (int k = 0; k < 3; ++k) point = point + x_[tri[k]] * bary[k];
      if (length(x_[particle] - point) < 1.e-6f) return true;
    }
  }
  return false;
}
bool Solver::excludedEdgeContact(const Stretch& a, const Stretch& b, float s, float t,
                                 bool continuous) const {
  if (a.a == b.a || a.a == b.b || a.b == b.a || a.b == b.b) return true;
  if (material_components_[a.a] == material_components_[b.a]) {
    const float u = rest_uv_[a.a][0] * (1.f - s) + rest_uv_[a.b][0] * s - rest_uv_[b.a][0] * (1.f - t) -
                    rest_uv_[b.b][0] * t;
    const float v = rest_uv_[a.a][1] * (1.f - s) + rest_uv_[a.b][1] * s - rest_uv_[b.a][1] * (1.f - t) -
                    rest_uv_[b.b][1] * t;
    return u * u + v * v <= self_exclusion_radius_ * self_exclusion_radius_;
  }
  const std::array<int, 2> av{a.a, a.b}, bv{b.a, b.b};
  const std::array<float, 2> ad{s * a.rest, (1.f - s) * a.rest}, bd{t * b.rest, (1.f - t) * b.rest};
  for (int i = 0; i < 2; ++i)
    for (int j = 0; j < 2; ++j)
      if (restDistance(av[i], bv[j]) + ad[i] + bd[j] <= (continuous ? 1.e-7f : self_exclusion_radius_))
        return true;
  return false;
}
float Solver::contactClearance(const ClothContact& contact) const {
  const float thickness = settings_.self_thickness;
  const auto& ids = contact.particles;
  if (!contact.edge) {
    float clearance = thickness;
    for (int j = 1; j < 4; ++j)
      if (folded_seam_partners_[ids[0]].count(ids[j]))
        clearance = std::min(clearance, thickness * std::max(0.f, 1.f + contact.coefficients[j]));
    return clearance;
  }
  const auto& first = stitched_partners_[ids[0]];
  const auto& second = stitched_partners_[ids[1]];
  const float a = contact.coefficients[1], b = -contact.coefficients[3];
  if (first.count(ids[2]) && second.count(ids[3])) return thickness * std::fabs(a - b);
  if (first.count(ids[3]) && second.count(ids[2])) return thickness * std::fabs(a + b - 1.f);
  float clearance = thickness;
  if (first.count(ids[2])) clearance = std::min(clearance, thickness * std::max(a, b));
  if (first.count(ids[3])) clearance = std::min(clearance, thickness * std::max(a, 1.f - b));
  if (second.count(ids[2])) clearance = std::min(clearance, thickness * std::max(1.f - a, b));
  if (second.count(ids[3])) clearance = std::min(clearance, thickness * std::max(1.f - a, 1.f - b));
  return clearance;
}
void Solver::updateContactFeature(ClothContact& contact) const {
  const auto& ids = contact.particles;
  DVec3 direction{};
  if (contact.edge) {
    const auto pair =
        closestEdgePoints(DVec3(x_[ids[0]]), DVec3(x_[ids[1]]), DVec3(x_[ids[2]]), DVec3(x_[ids[3]]));
    const float first = static_cast<float>(pair.first), second = static_cast<float>(pair.second);
    contact.coefficients = {1.f - first, first, second - 1.f, -second};
    direction = pair.delta;
  } else {
    BodyMesh::Feature feature;
    const Vec3 point = closestPointOnTriangle(x_[ids[0]], x_[ids[1]], x_[ids[2]], x_[ids[3]], &feature);
    direction = feature == BodyMesh::Feature::Face
                    ? cross(DVec3(x_[ids[2]]) - DVec3(x_[ids[1]]), DVec3(x_[ids[3]]) - DVec3(x_[ids[1]]))
                    : DVec3(x_[ids[0]]) - DVec3(point);
    std::array<float, 3> bary{};
    if (barycentricOnTriangle(point, x_[ids[1]], x_[ids[2]], x_[ids[3]], bary))
      contact.coefficients = {1.f, -bary[0], -bary[1], -bary[2]};
  }
  Vec3 before{};
  for (int k = 0; k < 4; ++k) before = before + previous_[ids[k]] * contact.coefficients[k];
  const double distance = length(direction);
  if (distance > 1.e-14) {
    contact.normal = (direction * (1. / distance)).single();
    if (dot(before, contact.normal) < 0.f) contact.normal = contact.normal * -1.f;
  }
  contact.clearance = contactClearance(contact);
}
void Solver::solveClothContacts(bool solve_positions, const std::vector<int>* impact_components) {
  ProfileScope discovery_time(settings_.profile_contacts, stats_.profile.discovery_ms);
  if (settings_.profile_contacts) ++stats_.profile.discovery_calls;
  const float thickness = settings_.self_thickness;
  if (!(thickness > 0.f)) return;
  if (self_exclusion_radius_ != 2.f * thickness) rebuildSelfExclusions();
  const auto predicted = x_;
  if (self_swept_body_.empty()) self_swept_body_.build(predicted, triangles_, true);
  self_swept_body_.refitSwept(previous_, predicted);
  // These bounds and areas belong to the immutable discovery snapshot. They
  // are rebuilt after every impact proposal, so moving geometry cannot leave
  // stale broadphase state.
  std::vector<Vec3> triangle_low(triangles_.size()), triangle_high(triangles_.size()),
                    triangle_area(triangles_.size());
  std::vector<float> triangle_magnitude(triangles_.size());
  for (std::size_t index = 0; index < triangles_.size(); ++index) {
    const auto& tri = triangles_[index];
    Vec3 low = minimum(previous_[tri[0]], predicted[tri[0]]),
         high = maximum(previous_[tri[0]], predicted[tri[0]]);
    for (int k = 1; k < 3; ++k) {
      low = minimum(low, minimum(previous_[tri[k]], predicted[tri[k]]));
      high = maximum(high, maximum(previous_[tri[k]], predicted[tri[k]]));
    }
    // The CCD predicate permits 1e-7 barycentric overshoot and 1e-7 metre
    // near contact. Enclose that numerical acceptance region as well.
    const Vec3 span = high - low;
    const Vec3 margin{1.e-7f + 2.e-7f * span.x, 1.e-7f + 2.e-7f * span.y,
                      1.e-7f + 2.e-7f * span.z};
    triangle_low[index] = {std::nextafter(low.x - margin.x, -INFINITY),
                           std::nextafter(low.y - margin.y, -INFINITY),
                           std::nextafter(low.z - margin.z, -INFINITY)};
    triangle_high[index] = {std::nextafter(high.x + margin.x, INFINITY),
                            std::nextafter(high.y + margin.y, INFINITY),
                            std::nextafter(high.z + margin.z, INFINITY)};
    triangle_area[index] = cross(predicted[tri[1]] - predicted[tri[0]],
                                 predicted[tri[2]] - predicted[tri[0]]);
    triangle_magnitude[index] = length(triangle_area[index]);
  }
  std::vector<Vec3> edge_low(stretch_.size()), edge_high(stretch_.size());
  for (std::size_t index = 0; index < stretch_.size(); ++index) {
    const auto& edge = stretch_[index];
    edge_low[index] = minimum(minimum(previous_[edge.a], previous_[edge.b]),
                              minimum(predicted[edge.a], predicted[edge.b]));
    edge_high[index] = maximum(maximum(previous_[edge.a], previous_[edge.b]),
                               maximum(predicted[edge.a], predicted[edge.b]));
  }
  cloth_contacts_.clear();
  const int workers =
      std::max(1, std::min(settings_.collision_threads,
                           static_cast<int>(std::max(1u, std::thread::hardware_concurrency()))));
  std::vector<std::vector<ClothContact>> batches(workers);
  std::vector<std::array<std::uint64_t, 6>> counters(workers);
  contactBatches(static_cast<int>(predicted.size()), workers, [&](int begin, int end, int worker) {
    std::vector<int> candidates;
    for (int i = begin; i < end; ++i) {
      self_swept_body_.querySegment(previous_[i], predicted[i], thickness, candidates);
      if (settings_.profile_contacts) counters[worker][0] += candidates.size();
      const Vec3 padding{thickness, thickness, thickness};
      const Vec3 low = minimum(previous_[i], predicted[i]) - padding,
                 high = maximum(previous_[i], predicted[i]) + padding;
      for (int index : candidates) {
        const auto& lo = triangle_low[index];
        const auto& hi = triangle_high[index];
        if (lo.x > high.x || lo.y > high.y || lo.z > high.z ||
            hi.x < low.x || hi.y < low.y || hi.z < low.z) continue;
        const auto& tri = triangles_[index];
        if (tri[0] == static_cast<int>(i) || tri[1] == static_cast<int>(i) || tri[2] == static_cast<int>(i))
          continue;
        // Impact discovery only merges components. A contact wholly inside an
        // existing component cannot merge it, even if later contacts expand it.
        if (impact_components && (*impact_components)[i] == (*impact_components)[tri[0]] &&
            (*impact_components)[i] == (*impact_components)[tri[1]] &&
            (*impact_components)[i] == (*impact_components)[tri[2]]) {
          if (settings_.profile_contacts) ++counters[worker][4];
          continue;
        }
        const Vec3 a = predicted[tri[0]], b = predicted[tri[1]], c = predicted[tri[2]],
                   area = triangle_area[index];
        const float magnitude = triangle_magnitude[index];
        if (magnitude <= 1.e-12f) continue;
        SweptTriangleHit hit;
        std::array<float, 3> bary{};
        Vec3 normal;
        if (settings_.profile_contacts) ++counters[worker][1];
        const bool crossed = sweptPointTriangle(previous_[i], predicted[i], previous_[tri[0]],
                                                previous_[tri[1]], previous_[tri[2]], a, b, c, hit);
        if (crossed) {
          bary = hit.bary;
          normal = hit.normal;
          if (isFoldedPartnerVertexContact(static_cast<int>(i), tri, hit.feature)) continue;
        } else {
          if (!solve_positions) continue;
          BodyMesh::Feature feature;
          const Vec3 point = closestPointOnTriangle(predicted[i], a, b, c, &feature),
                     delta = predicted[i] - point;
          const float distance = length(delta);
          if (distance >= thickness || !barycentricOnTriangle(point, a, b, c, bary)) continue;
          if (isFoldedPartnerVertexContact(static_cast<int>(i), tri, feature)) continue;
          normal = distance > 1.e-9f ? delta * (1.f / distance) : area * (1.f / magnitude);
          const Vec3 before = previous_[i] - previous_[tri[0]] * bary[0] - previous_[tri[1]] * bary[1] -
                              previous_[tri[2]] * bary[2];
          if (dot(before, normal) < 0.f) normal = normal * -1.f;
        }
        if (excludedVertexContact(static_cast<int>(i), tri, bary, crossed)) continue;
        ClothContact contact{{static_cast<int>(i), tri[0], tri[1], tri[2]},
                             {1.f, -bary[0], -bary[1], -bary[2]},
                             normal,
                             0.f,
                             crossed,
                             crossed ? hit.time : 1.f,
                             false};
        contact.clearance = contactClearance(contact);
        batches[worker].push_back(contact);
      }
    }
  });
  for (auto& batch : batches) {
    cloth_contacts_.insert(cloth_contacts_.end(), batch.begin(), batch.end());
    batch.clear();
  }
  if (self_edge_body_.empty()) {
    std::vector<std::array<int, 3>> edges;
    edges.reserve(stretch_.size());
    for (const auto& edge : stretch_) edges.push_back({edge.a, edge.b, edge.b});
    self_edge_body_.build(predicted, edges, true);
  }
  self_edge_body_.refitSwept(previous_, predicted);
  const Vec3 pad{thickness, thickness, thickness};
  contactBatches(static_cast<int>(stretch_.size()), workers, [&](int begin, int end, int worker) {
    std::vector<int> candidates;
    for (int i = begin; i < end; ++i) {
      const auto& a = stretch_[i];
      const Vec3 low = edge_low[i] - pad, high = edge_high[i] + pad;
      self_edge_body_.queryBox(low, high, candidates);
      if (settings_.profile_contacts) counters[worker][2] += candidates.size();
      for (int j : candidates) {
        if (j <= static_cast<int>(i)) continue;
        const auto& b = stretch_[j];
        if (a.a == b.a || a.a == b.b || a.b == b.a || a.b == b.b) continue;
        const Vec3 blo = edge_low[j], bhi = edge_high[j];
        if (blo.x > high.x || blo.y > high.y || blo.z > high.z || bhi.x < low.x || bhi.y < low.y ||
            bhi.z < low.z)
          continue;
        if (impact_components && (*impact_components)[a.a] == (*impact_components)[a.b] &&
            (*impact_components)[a.a] == (*impact_components)[b.a] &&
            (*impact_components)[a.a] == (*impact_components)[b.b]) {
          if (settings_.profile_contacts) ++counters[worker][5];
          continue;
        }
        const auto& pa = stitched_partners_[a.a];
        const auto& pb = stitched_partners_[a.b];
        const bool paired_forward = pa.count(b.a) && pb.count(b.b),
                   paired_reverse = pa.count(b.b) && pb.count(b.a);
        if ((paired_forward && length(x_[a.a] - x_[b.a]) < 1.e-6f && length(x_[a.b] - x_[b.b]) < 1.e-6f) ||
            (paired_reverse && length(x_[a.a] - x_[b.b]) < 1.e-6f && length(x_[a.b] - x_[b.a]) < 1.e-6f))
          continue;
        SweptEdgeHit hit;
        if (settings_.profile_contacts) ++counters[worker][3];
        const bool crossed =
            sweptEdgeEdges(previous_[a.a], previous_[a.b], previous_[b.a], previous_[b.b], predicted[a.a],
                           predicted[a.b], predicted[b.a], predicted[b.b], hit);
        if (!crossed && !solve_positions) continue;
        EdgePointPair pair{};
        float distance = 0.f;
        if (!crossed) {
          pair = closestEdgePoints(DVec3(predicted[a.a]), DVec3(predicted[a.b]),
                                   DVec3(predicted[b.a]), DVec3(predicted[b.b]));
          distance = static_cast<float>(length(pair.delta));
          if (distance >= thickness) continue;
        }
        const float s = crossed ? hit.first : static_cast<float>(pair.first),
                    t = crossed ? hit.second : static_cast<float>(pair.second);
        if (excludedEdgeContact(a, b, s, t, crossed)) continue;
        Vec3 normal = hit.normal;
        if (!crossed) {
          if (distance <= 1.e-9f) continue;
          normal = (pair.delta * (1. / distance)).single();
          const Vec3 before = previous_[a.a] * (1.f - s) + previous_[a.b] * s - previous_[b.a] * (1.f - t) -
                              previous_[b.b] * t;
          if (dot(before, normal) < 0.f) normal = normal * -1.f;
        }
        ClothContact contact{{a.a, a.b, b.a, b.b},
                             {1.f - s, s, t - 1.f, -t},
                             normal,
                             0.f,
                             crossed,
                             crossed ? hit.time : 1.f,
                             true};
        contact.clearance = contactClearance(contact);
        batches[worker].push_back(contact);
      }
    }
  });
  for (auto& batch : batches) cloth_contacts_.insert(cloth_contacts_.end(), batch.begin(), batch.end());
  if (settings_.profile_contacts)
    for (const auto& count : counters) {
      stats_.profile.vertex_candidates += count[0];
      stats_.profile.vertex_ccd_tests += count[1];
      stats_.profile.edge_candidates += count[2];
      stats_.profile.edge_ccd_tests += count[3];
      stats_.profile.impact_vertex_skips += count[4];
      stats_.profile.impact_edge_skips += count[5];
    }
  if (!solve_positions) return;
  // Discovery and projection share one call but are timed apart.
  if (discovery_time.output) {
    *discovery_time.output += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - discovery_time.start).count();
    discovery_time.output = nullptr;
  }
  ProfileScope projection_time(settings_.profile_contacts, stats_.profile.projection_ms);
  for (int iteration = 0; iteration < 8; ++iteration) {
    float maximum = 0.f;
    for (auto& contact : cloth_contacts_) {
      updateContactFeature(contact);
      Vec3 delta{}, relative{};
      float weight = 0.f;
      for (int k = 0; k < 4; ++k) {
        const int i = contact.particles[k];
        const float c = contact.coefficients[k];
        delta = delta + x_[i] * c;
        relative = relative + (x_[i] - previous_[i] - contact_correction_[i]) * c;
        weight += w_[i] * c * c;
      }
      const float gap = contact.clearance - dot(delta, contact.normal);
      if (gap <= 1.e-7f || weight <= 0.f) continue;
      maximum = std::max(maximum, gap);
      const float excluded = std::max(0.f, gap - std::max(0.f, -dot(relative, contact.normal))) / gap;
      for (int k = 0; k < 4; ++k) {
        const int i = contact.particles[k];
        const Vec3 push = contact.normal * (gap / weight * w_[i] * contact.coefficients[k]);
        x_[i] = x_[i] + push;
        contact_correction_[i] = contact_correction_[i] + push * excluded;
      }
      if (iteration == 0) {
        ++stats_.self_contacts;
        if (contact.continuous) ++stats_.self_continuous_hits;
      }
    }
    if (maximum < 1.e-6f) break;
  }
  requirePoints(x_, "cloth contacts produced non-finite positions");
}

void Solver::projectContactVelocities() {
  for (auto& contact : cloth_contacts_) updateContactFeature(contact);
  for (int iteration = 0; iteration < 3; ++iteration) {
    for (const auto& contact : cloth_contacts_) {
      Vec3 relative{}, separation{};
      float weight = 0.f;
      for (int k = 0; k < 4; ++k) {
        const int i = contact.particles[k];
        const float c = contact.coefficients[k];
        relative = relative + v_[i] * c;
        separation = separation + x_[i] * c;
        weight += w_[i] * c * c;
      }
      if (dot(separation, contact.normal) > contact.clearance + 1.e-6f) continue;
      const float speed = dot(relative, contact.normal);
      if (speed >= 0.f || weight <= 0.f) continue;
      for (int k = 0; k < 4; ++k) {
        const int i = contact.particles[k];
        v_[i] = v_[i] - contact.normal * (speed / weight * w_[i] * contact.coefficients[k]);
      }
    }
    for (std::size_t i = 0; i < v_.size(); ++i) {
      const auto& contact = body_contacts_[i];
      for (int k = 0; k < contact.count; ++k)
        v_[i] = v_[i] - contact.normals[k] * std::min(0.f, dot(v_[i], contact.normals[k]));
    }
  }
}

// Rigid impact zones after Bridson, Fedkiw and Anderson, SIGGRAPH 2002, section 7
void Solver::resolveRigidImpacts() {
  ProfileScope impact_time(settings_.profile_contacts, stats_.profile.impact_ms);
  if (settings_.self_thickness <= 0.f) return;
  auto projected_contacts = std::move(cloth_contacts_);
  std::vector<int> parent(x_.size());
  std::iota(parent.begin(), parent.end(), 0);
  auto root = [&](int i) {
    while (parent[i] != i) {
      parent[i] = parent[parent[i]];
      i = parent[i];
    }
    return i;
  };
  for (const auto& seam : seams_) {
    const float closed = seam.rest_length < 0.f ? settings_.sew_rest : seam.rest_length;
    if (closed == 0.f && seam.remaining == 0.f && seam.strength >= 1.f &&
        length(previous_[seam.a] - previous_[seam.b]) == 0.f)
      parent[root(seam.b)] = root(seam.a);
  }
  std::vector<std::uint8_t> frozen(x_.size(), 0);
  auto join = [&](int first, int i) {
    const int other = root(i);
    frozen[first] = frozen[first] || frozen[other];
    parent[other] = first;
  };
  const auto proposal = x_;
#ifdef GARMENT_DIAGNOSTICS
  int used = 0, largest = 0;
#endif
  for (;;) {
    if (settings_.profile_contacts) ++stats_.profile.impact_passes;
    // Snapshot on the owning thread: workers never compress or mutate the
    // disjoint-set forest, and no labels survive this impact proposal.
    std::vector<int> components(x_.size());
    for (std::size_t i = 0; i < x_.size(); ++i) components[i] = root(static_cast<int>(i));
    solveClothContacts(false, &components);
    int hits = 0;
    for (const auto& contact : cloth_contacts_)
      if (contact.continuous) {
        const int first = root(contact.particles[0]);
        bool joined = true;
        for (int i : contact.particles)
          if (root(i) != first) joined = false;
        if (joined) continue;
        ++hits;
        for (int i : contact.particles) join(first, i);
      }
    const int workers =
        std::max(1, std::min(settings_.collision_threads,
                             static_cast<int>(std::max(1u, std::thread::hardware_concurrency()))));
    std::vector<Vec3> current_low(triangles_.size()), current_high(triangles_.size());
    for (std::size_t index = 0; index < triangles_.size(); ++index) {
      const auto& t = triangles_[index];
      current_low[index] = minimum(x_[t[0]], minimum(x_[t[1]], x_[t[2]]));
      current_high[index] = maximum(x_[t[0]], maximum(x_[t[1]], x_[t[2]]));
    }
    std::vector<std::vector<std::array<int, 2>>> intersections(workers);
    std::vector<std::uint64_t> intersection_skips(workers, 0);
    // Contacts may have joined zones. Refresh labels before triangle tests;
    // frozen flags are read-only until the workers complete.
    for (std::size_t i = 0; i < x_.size(); ++i) components[i] = root(static_cast<int>(i));
    contactBatches(static_cast<int>(triangles_.size()), workers, [&](int begin, int end, int worker) {
      std::vector<int> candidates;
      for (int index = begin; index < end; ++index) {
        const auto& a = triangles_[index];
        const auto low = current_low[index], high = current_high[index];
        self_swept_body_.queryBox(low, high, candidates);
        for (int other : candidates) {
          if (other <= index) continue;
          const auto& b = triangles_[other];
          const auto blo = current_low[other], bhi = current_high[other];
          if (blo.x > high.x || blo.y > high.y || blo.z > high.z || bhi.x < low.x || bhi.y < low.y ||
              bhi.z < low.z)
            continue;
          const int component = components[a[0]];
          // A worsening intersection can freeze an unfrozen zone. Retain that
          // predicate unless all six corners already belong to a frozen zone.
          if (frozen[component] && components[a[1]] == component && components[a[2]] == component &&
              components[b[0]] == component && components[b[1]] == component && components[b[2]] == component) {
            if (settings_.profile_contacts) ++intersection_skips[worker];
            continue;
          }
          const double current =
              triangleIntersectionSpan({x_[a[0]], x_[a[1]], x_[a[2]]}, {x_[b[0]], x_[b[1]], x_[b[2]]});
          if (current <= 1.e-7) continue;
          const double previous =
              triangleIntersectionSpan({previous_[a[0]], previous_[a[1]], previous_[a[2]]},
                                       {previous_[b[0]], previous_[b[1]], previous_[b[2]]});
          if (current <= previous) continue;
          intersections[worker].push_back({index, other});
        }
      }
    });
    if (settings_.profile_contacts)
      for (auto count : intersection_skips) stats_.profile.impact_triangle_skips += count;
    for (const auto& batch : intersections)
      for (const auto& pair : batch) {
        const auto& a = triangles_[pair[0]];
        const auto& b = triangles_[pair[1]];
        const int first = root(a[0]);
        bool joined = true;
        for (int i : a)
          if (root(i) != first) joined = false;
        for (int i : b)
          if (root(i) != first) joined = false;
        if (joined) {
          if (!frozen[first]) {
            frozen[first] = 1;
            ++hits;
          }
          continue;
        }
        ++hits;
        for (int i : a) join(first, i);
        for (int i : b) join(first, i);
      }
    if (!hits) break;
#ifdef GARMENT_DIAGNOSTICS
    ++used;
#endif
    std::vector<std::vector<int>> groups(x_.size());
    for (std::size_t i = 0; i < x_.size(); ++i)
      groups[root(static_cast<int>(i))].push_back(static_cast<int>(i));
    for (const auto& group : groups) {
      if (group.size() < 2) continue;
#ifdef GARMENT_DIAGNOSTICS
      largest = std::max(largest, static_cast<int>(group.size()));
#endif
      bool anchored = frozen[root(group[0])] != 0;
      double mass = 0.;
      DVec3 center{}, translation{};
      for (int i : group) {
        if (w_[i] <= 0.f) {
          anchored = true;
          break;
        }
        const double m = 1. / w_[i];
        mass += m;
        center = center + DVec3(previous_[i]) * m;
        translation = translation + (DVec3(proposal[i]) - DVec3(previous_[i])) * m;
      }
      if (anchored || mass <= 0.) {
        for (int i : group) {
          contact_correction_[i] = {};
          x_[i] = previous_[i];
        }
        continue;
      }
      center = center * (1. / mass);
      translation = translation * (1. / mass);
      std::array<std::array<double, 3>, 3> inertia{};
      DVec3 momentum{};
      for (int i : group) {
        const double m = 1. / w_[i];
        const auto r = DVec3(previous_[i]) - center,
                   d = DVec3(proposal[i]) - DVec3(previous_[i]) - translation;
        momentum = momentum + cross(r, d) * m;
        const std::array<double, 3> a{r.x, r.y, r.z};
        const double rr = dot(r, r);
        for (int k = 0; k < 3; ++k)
          for (int j = 0; j < 3; ++j) inertia[k][j] += m * ((k == j ? rr : 0.) - a[k] * a[j]);
      }
      // Tikhonov regularization for collinear contact clusters.
      const double trace = inertia[0][0] + inertia[1][1] + inertia[2][2];
      for (int k = 0; k < 3; ++k) inertia[k][k] += std::max(1.e-20, trace * 1.e-10);
      DVec3 row0{inertia[0][0], inertia[0][1], inertia[0][2]},
          row1{inertia[1][0], inertia[1][1], inertia[1][2]},
          row2{inertia[2][0], inertia[2][1], inertia[2][2]};
      const double det = dot(row0, cross(row1, row2));
      DVec3 omega{};
      if (std::fabs(det) > 1.e-35)
        omega = {dot(momentum, cross(row1, row2)) / det, dot(momentum, cross(row2, row0)) / det,
                 dot(momentum, cross(row0, row1)) / det};
      const double angle = length(omega);
      const auto axis = angle > 1.e-12 ? omega * (1. / angle) : DVec3{};
      for (int i : group) {
        const auto r = DVec3(previous_[i]) - center;
        const auto rotated = angle > 1.e-12 ? r * std::cos(angle) + cross(axis, r) * std::sin(angle) +
                                                  axis * (dot(axis, r) * (1. - std::cos(angle)))
                                            : r;
        const Vec3 next = (center + translation + rotated).single();
        contact_correction_[i] = {};
        x_[i] = next;
      }
      Vec3 body_translation{};
      for (int pass = 0; pass < 8; ++pass) {
        float error = 0.f;
        for (int i : group)
          for (int k = 0; k < body_contacts_[i].count; ++k) {
            const auto& contact = body_contacts_[i];
            const float deficit =
                settings_.thickness - dot(x_[i] + body_translation - contact.points[k], contact.normals[k]);
            error = std::max(error, deficit);
            if (deficit > 1.e-7f) body_translation = body_translation + contact.normals[k] * deficit;
          }
        if (error < 1.e-6f) break;
      }
      for (int i : group) x_[i] = x_[i] + body_translation;
    }
  }
#ifdef GARMENT_DIAGNOSTICS
  std::cerr << "RIZ " << used << " " << largest << "\n";
#endif
  cloth_contacts_ = std::move(projected_contacts);
  requirePoints(x_, "rigid impact resolution produced non-finite positions");
}

}  // namespace garment
