#include "garment_solver.h"
#include "garment_ccd.h"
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

// Read-only contact diagnostics of the current state, reusing the solver's contact geometry and sewing exclusions
ContactAudit Solver::inspectContacts(std::uint64_t budget, std::size_t witness_limit) {
  if (!budget) throw std::invalid_argument("contact diagnostic budget must be positive");
  validateSettings();
  if (self_exclusion_radius_ != 2.f * settings_.self_thickness) rebuildSelfExclusions();
  ContactAudit result;
  BodyMesh cloth;
  cloth.build(x_, triangles_, true);
  std::vector<int> candidates;
  auto spend = [&]() { if (result.tested_pairs >= budget) { result.budget_complete = false; return false; }
                      ++result.tested_pairs; return true; };
  auto emit = [&](const char* kind, std::array<int,4> ids, std::array<int,2> tris,
                  double gap, double clearance) {
    ++result.violations;
    if (result.witnesses.size() < witness_limit)
      result.witnesses.push_back({kind, ids, tris, gap, clearance});
  };
  const float thickness = settings_.self_thickness;
  if (thickness > 0.f) {
    for (std::size_t i = 0; i < x_.size(); ++i) {
      cloth.query(x_[i], thickness, candidates);
      for (int index : candidates) {
        if (!spend()) return result;
        const auto& t = triangles_[index];
        if (t[0] == static_cast<int>(i) || t[1] == static_cast<int>(i) || t[2] == static_cast<int>(i)) continue;
        BodyMesh::Feature feature;
        const Vec3 q = closestPointOnTriangle(x_[i],x_[t[0]],x_[t[1]],x_[t[2]],&feature);
        std::array<float,3> bary;
        if (!barycentricOnTriangle(q,x_[t[0]],x_[t[1]],x_[t[2]],bary)) continue;
        if (excludedVertexContact(static_cast<int>(i),t,bary,false) ||
            isFoldedPartnerVertexContact(static_cast<int>(i),t,feature)) continue;
        ClothContact contact{{static_cast<int>(i),t[0],t[1],t[2]},
                             {1.f,-bary[0],-bary[1],-bary[2]}, {},0.f,false,1.f,false};
        const double clearance=contactClearance(contact), gap=length(x_[i]-q);
        if (gap < clearance)
          emit("CLOTH_VERTEX_FACE",contact.particles,{-1,index},gap,clearance);
      }
    }
    std::vector<std::array<int,3>> edges;
    for (const auto& e : stretch_) edges.push_back({e.a,e.b,e.b});
    BodyMesh edge_mesh; edge_mesh.build(x_,edges,true);
    const Vec3 pad{thickness,thickness,thickness};
    for (std::size_t i=0;i<stretch_.size();++i) {
      const auto& a=stretch_[i];
      edge_mesh.queryBox(minimum(x_[a.a],x_[a.b])-pad,maximum(x_[a.a],x_[a.b])+pad,candidates);
      for (int j:candidates) {
        if (j<=static_cast<int>(i)) continue;
        if (!spend()) return result;
        const auto& b=stretch_[j];
        auto pair=closestEdgePoints(DVec3(x_[a.a]),DVec3(x_[a.b]),DVec3(x_[b.a]),DVec3(x_[b.b]));
        const float s=static_cast<float>(pair.first), t=static_cast<float>(pair.second);
        if (excludedEdgeContact(a,b,s,t,false)) continue;
        ClothContact contact{{a.a,a.b,b.a,b.b},{1.f-s,s,t-1.f,-t},{},0.f,false,1.f,true};
        const double clearance=contactClearance(contact),gap=length(pair.delta);
        if (gap<clearance) emit("CLOTH_EDGE_EDGE",contact.particles,{-1,-1},gap,clearance);
      }
    }
  }
  for (std::size_t i=0;i<triangles_.size();++i) {
    const auto& a=triangles_[i];
    const Vec3 low=minimum(x_[a[0]],minimum(x_[a[1]],x_[a[2]])),
               high=maximum(x_[a[0]],maximum(x_[a[1]],x_[a[2]]));
    cloth.queryBox(low,high,candidates);
    for (int j:candidates) {
      if (j<=static_cast<int>(i)) continue;
      if (!spend()) return result;
      const auto& b=triangles_[j];
      const double span=triangleIntersectionSpan({x_[a[0]],x_[a[1]],x_[a[2]]},
                                                 {x_[b[0]],x_[b[1]],x_[b[2]]});
      if (span>1.e-7) emit("CLOTH_TRIANGLE_CROSSING",{a[0],a[1],a[2],-1},{static_cast<int>(i),j},0.,span);
    }
  }
  if (!body_.empty()) {
    const float clearance=settings_.thickness;
    for (std::size_t i=0;i<x_.size();++i) {
      body_.query(x_[i],clearance,candidates);
      for (int j:candidates) {
        if (!spend()) return result;
        const auto& t=body_.triangles()[j];const auto& v=body_.vertices();
        const Vec3 q=closestPointOnTriangle(x_[i],v[t[0]],v[t[1]],v[t[2]]);
        const double gap=length(x_[i]-q);
        if (gap<clearance) emit("CLOTH_VERTEX_AVATAR_FACE",{static_cast<int>(i),-1,-1,-1},{-1,j},gap,clearance);
      }
    }
    for (std::size_t i=0;i<triangles_.size();++i) {
      const auto& a=triangles_[i];
      body_.queryBox(minimum(x_[a[0]],minimum(x_[a[1]],x_[a[2]])),
                     maximum(x_[a[0]],maximum(x_[a[1]],x_[a[2]])),candidates);
      for (int j:candidates) {
        if (!spend()) return result;
        const auto& b=body_.triangles()[j]; const auto& v=body_.vertices();
        const double span=triangleIntersectionSpan({x_[a[0]],x_[a[1]],x_[a[2]]},{v[b[0]],v[b[1]],v[b[2]]});
        if (span>1.e-7) emit("CLOTH_AVATAR_TRIANGLE_CROSSING",{a[0],a[1],a[2],-1},{static_cast<int>(i),j},0.,span);
      }
    }
  }
  return result;
}

}  // namespace garment
