#include "geometry_bindings.h"

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>
#include "material_domain.h"
#include "material_curve.h"
#include "material_edges.h"

namespace py = pybind11;
using Coordinates = py::array_t<double, py::array::c_style | py::array::forcecast>;
using Indices = py::array_t<std::int64_t, py::array::c_style | py::array::forcecast>;
using Point = std::array<double, 2>;

namespace {

namespace planar {
struct Witness {
  std::size_t first, second;
  std::string kind;
  std::vector<std::int64_t> featureA, featureB;
};
struct Result {
  bool complete = true;
  std::size_t nodePairs = 0, testedPairs = 0, violations = 0;
  std::vector<Witness> witnesses;
};
}

class MaterialChart {
  friend class MaterialTransfer;
  struct Triangle {
    std::array<std::int64_t, 3> vertices;
    std::int64_t sourceId;
    Point low{}, high{};
    int winding = 0;
  };
  struct Node {
    Point low, high;
    std::size_t begin, end;
    int left = -1, right = -1;
  };
  std::vector<Point> points;
  std::vector<Triangle> triangles;
  std::vector<std::size_t> order;
  std::vector<Node> nodes;
  std::string sourcePanel;

  static bool boxesIntersect(const Point& lowA, const Point& highA, const Point& lowB, const Point& highB) {
    return lowA[0] <= highB[0] && lowB[0] <= highA[0] && lowA[1] <= highB[1] && lowB[1] <= highA[1];
  }
  void initializeSpatialIndex() {
    for (auto& tri : triangles) {
      tri.winding = domain::orient(points[tri.vertices[0]], points[tri.vertices[1]], points[tri.vertices[2]]);
      tri.low = {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
      tri.high = {-tri.low[0], -tri.low[1]};
      for (auto vertex : tri.vertices) for (int axis = 0; axis < 2; ++axis) {
        tri.low[axis] = std::min(tri.low[axis], points[vertex][axis]);
        tri.high[axis] = std::max(tri.high[axis], points[vertex][axis]);
      }
    }
    order.resize(triangles.size()); std::iota(order.begin(), order.end(), 0);
    nodes.reserve(triangles.size() * 2);
    if (!triangles.empty()) build(0, triangles.size());
  }
  MaterialChart(const MaterialChart& topology, std::vector<Point> coordinates)
      : points(std::move(coordinates)), triangles(topology.triangles), sourcePanel(topology.sourcePanel) {
    initializeSpatialIndex();
  }
  bool invalidIntersection(std::size_t first, std::size_t second, planar::Witness& witness) const {
    const auto& a = triangles[first].vertices; const auto& b = triangles[second].vertices;
    std::vector<std::int64_t> shared;
    for (auto v : a) if (std::find(b.begin(), b.end(), v) != b.end()) shared.push_back(v);
    witness = {first, second, "", {}, {}};
    if (shared.size() == 3) {
      witness.kind = "DUPLICATE_TRIANGLE";
      witness.featureA.assign(a.begin(), a.end()); witness.featureB.assign(b.begin(), b.end());
      return true;
    }
    if (shared.size() == 2) {
      auto otherA = *std::find_if(a.begin(), a.end(), [&](auto v) { return v != shared[0] && v != shared[1]; });
      auto otherB = *std::find_if(b.begin(), b.end(), [&](auto v) { return v != shared[0] && v != shared[1]; });
      if (domain::orient(points[shared[0]], points[shared[1]], points[otherA]) *
          domain::orient(points[shared[0]], points[shared[1]], points[otherB]) < 0) return false;
      witness.kind = "INTERIOR_OVERLAP"; witness.featureA = shared; witness.featureB = shared;
      return true;
    }
    std::array<std::array<int, 3>, 3> sideA{}, sideB{};
    auto separate = [&](const auto& edgeTriangle, const auto& otherTriangle, int winding, auto& signs) {
      for (int i = 0; i < 3; ++i) {
        auto start = edgeTriangle[i], end = edgeTriangle[(i + 1) % 3];
        bool exterior = true, authored = true;
        for (int j = 0; j < 3; ++j) {
          auto vertex = otherTriangle[j];
          signs[i][j] = (vertex == start || vertex == end) ? 0 : domain::orient(points[start], points[end], points[vertex]);
          if (signs[i][j] * winding > 0) exterior = false;
          if (!signs[i][j] && vertex != start && vertex != end) authored = false;
        }
        // Intersection on a separating support line is legal only at its shared indexed vertices.
        if (exterior && authored) return true;
      }
      return false;
    };
    if (separate(a, b, triangles[first].winding, sideA) || separate(b, a, triangles[second].winding, sideB)) return false;
    for (int j = 0; j < 3; ++j) if (sideB[0][j] * triangles[second].winding > 0 &&
        sideB[1][j] * triangles[second].winding > 0 && sideB[2][j] * triangles[second].winding > 0) {
      witness.kind = "INTERIOR_OVERLAP"; witness.featureA = {a[j]}; witness.featureB.assign(b.begin(), b.end()); return true;
    }
    for (int j = 0; j < 3; ++j) if (sideA[0][j] * triangles[first].winding > 0 &&
        sideA[1][j] * triangles[first].winding > 0 && sideA[2][j] * triangles[first].winding > 0) {
      witness.kind = "INTERIOR_OVERLAP"; witness.featureA.assign(a.begin(), a.end()); witness.featureB = {b[j]}; return true;
    }
    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) {
      auto a0 = a[i], a1 = a[(i + 1) % 3], b0 = b[j], b1 = b[(j + 1) % 3];
      const auto& p = points[a0]; const auto& q = points[a1];
      const auto& r = points[b0]; const auto& s = points[b1];
      auto boundsContain = [](const Point& low, const Point& high, const Point& point) {
        return std::min(low[0], high[0]) <= point[0] && point[0] <= std::max(low[0], high[0]) &&
               std::min(low[1], high[1]) <= point[1] && point[1] <= std::max(low[1], high[1]);
      };
      bool rOn = !sideA[i][j] && boundsContain(p,q,r), sOn = !sideA[i][(j+1)%3] && boundsContain(p,q,s);
      bool pOn = !sideB[j][i] && boundsContain(r,s,p), qOn = !sideB[j][(i+1)%3] && boundsContain(r,s,q);
      bool proper = sideA[i][j] * sideA[i][(j+1)%3] < 0 && sideB[j][i] * sideB[j][(i+1)%3] < 0;
      if (!proper && !rOn && !sOn && !pOn && !qOn) continue;
      bool legal = !proper && shared.size() == 1;
      if (legal) {
        legal = (!pOn || p == points[shared[0]]) && (!qOn || q == points[shared[0]]) &&
                (!rOn || r == points[shared[0]]) && (!sOn || s == points[shared[0]]);
      }
      if (legal) continue;
      witness.kind = proper ? "INTERIOR_OVERLAP" : "UNAUTHORED_BOUNDARY_CONTACT";
      witness.featureA = {a0, a1}; witness.featureB = {b0, b1}; return true;
    }
    return false;
  }
  void inspectNodePair(int first, int second, std::size_t budget, std::size_t witnessLimit, planar::Result& result) const {
    if (!result.complete) return;
    ++result.nodePairs;
    const auto& a = nodes[first]; const auto& b = nodes[second];
    if (!boxesIntersect(a.low, a.high, b.low, b.high)) return;
    if (a.left < 0 && b.left < 0) {
      for (auto i = a.begin; i < a.end; ++i) for (auto j = (first == second ? i + 1 : b.begin); j < b.end; ++j) {
        auto x = order[i], y = order[j];
        if (x > y) std::swap(x, y);
        const auto& xtri = triangles[x]; const auto& ytri = triangles[y];
        if (!boxesIntersect(xtri.low, xtri.high, ytri.low, ytri.high)) continue;
        if (result.testedPairs == budget) { result.complete = false; return; }
        ++result.testedPairs;
        planar::Witness witness;
        if (invalidIntersection(x, y, witness)) {
          ++result.violations;
          if (result.witnesses.size() < witnessLimit) result.witnesses.push_back(std::move(witness));
        }
      }
    } else if (first == second) {
      inspectNodePair(a.left, a.left, budget, witnessLimit, result);
      inspectNodePair(a.left, a.right, budget, witnessLimit, result);
      inspectNodePair(a.right, a.right, budget, witnessLimit, result);
    } else if (b.left < 0 || (a.left >= 0 && a.end - a.begin >= b.end - b.begin)) {
      inspectNodePair(a.left, second, budget, witnessLimit, result);
      inspectNodePair(a.right, second, budget, witnessLimit, result);
    } else {
      inspectNodePair(first, b.left, budget, witnessLimit, result);
      inspectNodePair(first, b.right, budget, witnessLimit, result);
    }
  }
  planar::Result inspectPlanar(std::size_t budget, std::size_t witnessLimit) const {
    if (!budget || !witnessLimit || witnessLimit > 1024)
      throw std::invalid_argument("Planar validation requires a positive pair budget and 1..1024 witnesses");
    planar::Result result;
    if (!nodes.empty()) inspectNodePair(0, 0, budget, witnessLimit, result);
    std::sort(result.witnesses.begin(), result.witnesses.end(), [](const auto& a, const auto& b) {
      return std::make_pair(a.first, a.second) < std::make_pair(b.first, b.second);
    });
    return result;
  }
  py::dict planarReport(const planar::Result& result) const {
    py::dict output;
    output["status"] = result.violations ? "INVALID" : (result.complete ? "VALID" : "INCOMPLETE");
    output["complete"] = result.complete; output["source_panel_id"] = sourcePanel;
    output["triangles"] = triangles.size(); output["node_pairs"] = result.nodePairs;
    output["tested_pairs"] = result.testedPairs; output["violation_count"] = result.violations;
    output["witnesses_truncated"] = result.violations > result.witnesses.size();
    py::list witnesses;
    for (const auto& witness : result.witnesses) {
      py::dict row;
      row["triangle_rows"] = std::array<std::size_t, 2>{witness.first, witness.second};
      row["source_triangle_ids"] = std::array<std::int64_t, 2>{triangles[witness.first].sourceId, triangles[witness.second].sourceId};
      row["kind"] = witness.kind; row["feature_a"] = witness.featureA; row["feature_b"] = witness.featureB;
      witnesses.append(std::move(row));
    }
    output["witnesses"] = std::move(witnesses);
    return output;
  }
  static long double orient(const Point& a, const Point& b, const Point& c) {
    return (static_cast<long double>(b[0]) - a[0]) * (static_cast<long double>(c[1]) - a[1])
         - (static_cast<long double>(b[1]) - a[1]) * (static_cast<long double>(c[0]) - a[0]);
  }
  int build(std::size_t begin, std::size_t end) {
    Node node;
    node.low = {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
    node.high = {-node.low[0], -node.low[1]};
    node.begin = begin; node.end = end;
    for (auto i = begin; i < end; ++i)
      for (auto vertex : triangles[order[i]].vertices)
        for (int axis = 0; axis < 2; ++axis) {
          node.low[axis] = std::min(node.low[axis], points[vertex][axis]);
          node.high[axis] = std::max(node.high[axis], points[vertex][axis]);
        }
    int index = static_cast<int>(nodes.size());
    nodes.push_back(node);
    if (end - begin > 8) {
      int axis = node.high[0] - node.low[0] >= node.high[1] - node.low[1] ? 0 : 1;
      auto middle = begin + (end - begin) / 2;
      auto centroid = [&](std::size_t item) {
        const auto& tri = triangles[item];
        return points[tri.vertices[0]][axis] / 3. + points[tri.vertices[1]][axis] / 3.
             + points[tri.vertices[2]][axis] / 3.;
      };
      std::nth_element(order.begin() + begin, order.begin() + middle, order.begin() + end,
        [&](auto a, auto b) { auto ca = centroid(a), cb = centroid(b); return ca == cb ? a < b : ca < cb; });
      auto left = build(begin, middle), right = build(middle, end);
      nodes[index].left = left; nodes[index].right = right;
    }
    return index;
  }
  void locatePoint(int nodeIndex, const Point& p, std::int64_t& hit, std::array<double, 3>& weights) const {
    const auto& node = nodes[nodeIndex];
    if (p[0] < node.low[0] || p[0] > node.high[0] || p[1] < node.low[1] || p[1] > node.high[1]) return;
    if (node.left >= 0) {
      locatePoint(node.left, p, hit, weights); locatePoint(node.right, p, hit, weights); return;
    }
    for (auto i = node.begin; i < node.end; ++i) {
      auto index = order[i];
      if (hit >= 0 && index >= static_cast<std::size_t>(hit)) continue;
      const auto& tri = triangles[index];
      const auto& a = points[tri.vertices[0]];
      const auto& b = points[tri.vertices[1]];
      const auto& c = points[tri.vertices[2]];
      auto denominator = orient(a, b, c);
      auto u = orient(b, c, p) / denominator, v = orient(c, a, p) / denominator, w = orient(a, b, p) / denominator;
      int direction=domain::orient(a,b,c);
      if (domain::orient(b,c,p)*direction>=0 && domain::orient(c,a,p)*direction>=0 && domain::orient(a,b,p)*direction>=0) {
        hit = static_cast<std::int64_t>(index);
        weights = {static_cast<double>(u), static_cast<double>(v), static_cast<double>(w)};
      }
    }
  }
  void nearestPoint(int nodeIndex, const Point& p, double& best, std::int64_t& hit,
                    std::array<double,3>& weights) const {
    const auto& node=nodes[nodeIndex];
    double box=0;
    for (int axis=0;axis<2;++axis) {
      double gap=std::max({node.low[axis]-p[axis],p[axis]-node.high[axis],0.0}); box+=gap*gap;
    }
    if (box>best) return;
    if (node.left>=0) { nearestPoint(node.left,p,best,hit,weights); nearestPoint(node.right,p,best,hit,weights); return; }
    for (auto row=node.begin;row<node.end;++row) {
      auto index=order[row]; const auto& tri=triangles[index];
      for (int j=0;j<3;++j) {
        int k=(j+1)%3; const auto& a=points[tri.vertices[j]]; const auto& b=points[tri.vertices[k]];
        double dx=b[0]-a[0],dy=b[1]-a[1];
        double t=std::clamp(((p[0]-a[0])*dx+(p[1]-a[1])*dy)/(dx*dx+dy*dy),0.0,1.0);
        double x=a[0]+t*dx-p[0],y=a[1]+t*dy-p[1],distance=x*x+y*y;
        if (distance<best || (distance==best && (hit<0 || index<static_cast<std::size_t>(hit)))) {
          best=distance; hit=static_cast<std::int64_t>(index); weights={0,0,0}; weights[j]=1-t; weights[k]=t;
        }
      }
    }
  }
public:
  MaterialChart(const std::string& panel, const Coordinates& uv, const Indices& faces, const Indices& ids)
      : sourcePanel(panel) {
    if (panel.empty()) throw std::invalid_argument("A stable source panel identifier is required");
    if (uv.ndim() != 2 || uv.shape(1) != 2 || faces.ndim() != 2 || faces.shape(1) != 3
        || ids.ndim() != 1 || ids.shape(0) != faces.shape(0))
      throw std::invalid_argument("Expected coordinates (N,2), triangles (M,3) and source triangle IDs (M,)");
    const auto u = uv.unchecked<2>(); const auto f = faces.unchecked<2>(); const auto identity = ids.unchecked<1>();
    points.reserve(uv.shape(0)); triangles.reserve(faces.shape(0));
    for (py::ssize_t i = 0; i < uv.shape(0); ++i) {
      if (!std::isfinite(u(i, 0)) || !std::isfinite(u(i, 1))) throw std::invalid_argument("Chart coordinates must be finite");
      points.push_back({u(i, 0), u(i, 1)});
    }
    for (py::ssize_t i = 0; i < faces.shape(0); ++i) {
      Triangle tri{{f(i, 0), f(i, 1), f(i, 2)}, identity(i)};
      for (auto vertex : tri.vertices)
        if (vertex < 0 || static_cast<std::size_t>(vertex) >= points.size())
          throw std::invalid_argument("Chart triangle has an invalid vertex index");
      if (tri.sourceId < 0) throw std::invalid_argument("Source triangle IDs must be nonnegative");
      if (domain::orient(points[tri.vertices[0]], points[tri.vertices[1]], points[tri.vertices[2]]) == 0)
        throw std::invalid_argument("Chart contains a degenerate triangle at source ID " + std::to_string(tri.sourceId));
      triangles.push_back(tri);
    }
    auto uniqueIds = std::vector<std::int64_t>(); uniqueIds.reserve(triangles.size());
    for (const auto& tri : triangles) uniqueIds.push_back(tri.sourceId);
    std::sort(uniqueIds.begin(), uniqueIds.end());
    if (std::adjacent_find(uniqueIds.begin(), uniqueIds.end()) != uniqueIds.end())
      throw std::invalid_argument("Source triangle IDs must be unique within a chart");
    { py::gil_scoped_release release; initializeSpatialIndex(); }
  }
  py::dict validatePlanar(std::size_t budget, std::size_t witnessLimit) const {
    planar::Result result;
    { py::gil_scoped_release release; result = inspectPlanar(budget, witnessLimit); }
    return planarReport(result);
  }
  py::tuple locate(const Coordinates& queries) const {
    if (queries.ndim() != 2 || queries.shape(1) != 2) throw std::invalid_argument("Query points must have shape (N,2)");
    const auto q = queries.unchecked<2>();
    for (py::ssize_t i = 0; i < queries.shape(0); ++i)
      if (!std::isfinite(q(i, 0)) || !std::isfinite(q(i, 1))) throw std::invalid_argument("Query points must be finite");
    Indices result(queries.shape(0)), sourceIds(queries.shape(0));
    Coordinates barycentric({queries.shape(0), py::ssize_t(3)});
    auto r = result.mutable_unchecked<1>(); auto s = sourceIds.mutable_unchecked<1>(); auto b = barycentric.mutable_unchecked<2>();
    {
      py::gil_scoped_release release;
      for (py::ssize_t i = 0; i < queries.shape(0); ++i) {
        std::int64_t hit = -1;
        std::array<double, 3> weights{0., 0., 0.};
        if (!nodes.empty()) locatePoint(0, {q(i, 0), q(i, 1)}, hit, weights);
        r(i) = hit; s(i) = hit < 0 ? -1 : triangles[hit].sourceId;
        for (int j = 0; j < 3; ++j) b(i, j) = weights[j];
      }
    }
    return py::make_tuple(result, sourceIds, barycentric);
  }
  py::tuple bind(const Coordinates& queries, double clearance) const {
    if (queries.ndim()!=2 || queries.shape(1)!=2 || !std::isfinite(clearance) || clearance<0)
      throw std::invalid_argument("Expected finite queries (N,2) and a nonnegative clearance bound");
    const auto q=queries.unchecked<2>();
    for (py::ssize_t i=0;i<queries.shape(0);++i)
      if (!std::isfinite(q(i,0)) || !std::isfinite(q(i,1))) throw std::invalid_argument("Queries must be finite");
    Indices rows(queries.shape(0)), ids(queries.shape(0));
    Coordinates bary({queries.shape(0),py::ssize_t(3)}),displacement(queries.shape(0));
    auto r=rows.mutable_unchecked<1>(); auto s=ids.mutable_unchecked<1>(); auto b=bary.mutable_unchecked<2>(); auto d=displacement.mutable_unchecked<1>();
    { py::gil_scoped_release release;
      for (py::ssize_t i=0;i<queries.shape(0);++i) {
        std::int64_t hit=-1; std::array<double,3> weights{0,0,0}; Point p{q(i,0),q(i,1)};
        double distance=0;
        if (!nodes.empty()) locatePoint(0,p,hit,weights);
        if (hit<0) {
          double squared=clearance*clearance;
          if (!nodes.empty()) nearestPoint(0,p,squared,hit,weights);
          distance=hit<0?std::numeric_limits<double>::infinity():std::sqrt(squared);
        }
        r(i)=hit; s(i)=hit<0?-1:triangles[hit].sourceId; d(i)=distance;
        for (int j=0;j<3;++j) b(i,j)=weights[j];
      }
    }
    return py::make_tuple(rows,ids,bary,displacement);
  }
  const std::string& panelId() const { return sourcePanel; }
  std::size_t triangleCount() const { return triangles.size(); }
};

// A piecewise-affine transfer that owns its destination and preserves chart witnesses
class MaterialTransfer {
  std::shared_ptr<MaterialChart> chart;
  std::vector<std::array<double,3>> destination;
  std::shared_ptr<MaterialChart> planarDestination;
  std::size_t dimensions;
public:
  MaterialTransfer(std::shared_ptr<MaterialChart> source, const Coordinates& target)
      : chart(std::move(source)) {
    if (target.ndim()!=2 || (target.shape(1)!=2 && target.shape(1)!=3)
        || static_cast<std::size_t>(target.shape(0))!=chart->points.size() || chart->triangles.empty())
      throw std::invalid_argument("Transfer requires paired destination vertices (N,2) or (N,3) and a nonempty chart");
    dimensions=static_cast<std::size_t>(target.shape(1));
    auto values=target.unchecked<2>(); destination.reserve(target.shape(0));
    for (py::ssize_t i=0;i<target.shape(0);++i) {
      std::array<double,3> point{0,0,0};
      for (std::size_t axis=0;axis<dimensions;++axis) {
        point[axis]=values(i,axis);
        if (!std::isfinite(point[axis]))
          throw std::invalid_argument("Nonfinite transfer destination: panel="+chart->sourcePanel+" vertex="+std::to_string(i));
      }
      destination.push_back(point);
    }
    if (dimensions==2) {
      py::gil_scoped_release release;
      for (const auto& triangle:chart->triangles) {
        const auto& v=triangle.vertices;
        Point a{destination[v[0]][0],destination[v[0]][1]},
              b{destination[v[1]][0],destination[v[1]][1]},
              c{destination[v[2]][0],destination[v[2]][1]};
        if (domain::orient(a,b,c)!=domain::orient(chart->points[v[0]],chart->points[v[1]],chart->points[v[2]]))
          throw std::invalid_argument("Collapsed or inverted material transfer: panel="+chart->sourcePanel+
                                      " source_triangle="+std::to_string(triangle.sourceId));
      }
      std::vector<Point> points; points.reserve(destination.size());
      for (const auto& point : destination) points.push_back({point[0], point[1]});
      planarDestination.reset(new MaterialChart(*chart, std::move(points)));
    }
  }
  py::dict validatePlanar(std::size_t budget, std::size_t witnessLimit) const {
    if (!planarDestination) throw std::invalid_argument("Planar transfer validation requires a 2D destination");
    planar::Result source, target;
    bool inspectTarget = false;
    { py::gil_scoped_release release;
      source = chart->inspectPlanar(budget, witnessLimit);
      inspectTarget = source.complete && !source.violations;
      if (inspectTarget) target = planarDestination->inspectPlanar(budget, witnessLimit);
    }
    py::dict output; output["source"] = chart->planarReport(source);
    py::dict destinationReport;
    if (inspectTarget) destinationReport = planarDestination->planarReport(target);
    else destinationReport["status"] = "NOT_CHECKED";
    output["destination"] = std::move(destinationReport);
    output["status"] = (inspectTarget ? target.violations : source.violations) ? "INVALID" :
                        ((inspectTarget ? target.complete : source.complete) ? "VALID" : "INCOMPLETE");
    output["source_panel_id"] = chart->sourcePanel;
    return output;
  }
  py::tuple map(const Coordinates& queries, double clearance, bool extrapolate) const {
    // Copy before releasing the GIL so concurrent caller edits cannot change a batch.
    Coordinates owned(queries.request());
    auto bindings=chart->bind(owned,clearance);
    auto rows=bindings[0].cast<Indices>(); auto bary=bindings[2].cast<Coordinates>();
    auto r=rows.unchecked<1>(); auto b=bary.mutable_unchecked<2>(); auto q=owned.unchecked<2>();
    Coordinates mapped({owned.shape(0),static_cast<py::ssize_t>(dimensions)});
    Coordinates jacobian({owned.shape(0),static_cast<py::ssize_t>(dimensions),py::ssize_t(2)});
    auto out=mapped.mutable_unchecked<2>(); auto derivative=jacobian.mutable_unchecked<3>();
    { py::gil_scoped_release release;
      for (py::ssize_t i=0;i<owned.shape(0);++i) {
        if (r(i)<0) {
          for (std::size_t axis=0;axis<dimensions;++axis) {
            out(i,axis)=std::numeric_limits<double>::quiet_NaN();
            derivative(i,axis,0)=derivative(i,axis,1)=out(i,axis);
          }
          continue;
        }
        const auto& vertices=chart->triangles[r(i)].vertices;
        const auto& a=chart->points[vertices[0]]; const auto& c1=chart->points[vertices[1]];
        const auto& c2=chart->points[vertices[2]];
        long double denominator=MaterialChart::orient(a,c1,c2);
        if (extrapolate) {
          Point p{q(i,0),q(i,1)};
          b(i,0)=static_cast<double>(MaterialChart::orient(c1,c2,p)/denominator);
          b(i,1)=static_cast<double>(MaterialChart::orient(c2,a,p)/denominator);
          b(i,2)=static_cast<double>(MaterialChart::orient(a,c1,p)/denominator);
        }
        for (std::size_t axis=0;axis<dimensions;++axis) {
          out(i,axis)=0;
          for (int j=0;j<3;++j) out(i,axis)+=b(i,j)*destination[vertices[j]][axis];
          long double d1=static_cast<long double>(destination[vertices[1]][axis])-destination[vertices[0]][axis];
          long double d2=static_cast<long double>(destination[vertices[2]][axis])-destination[vertices[0]][axis];
          derivative(i,axis,0)=static_cast<double>((d1*(static_cast<long double>(c2[1])-a[1])-d2*(static_cast<long double>(c1[1])-a[1]))/denominator);
          derivative(i,axis,1)=static_cast<double>((d2*(static_cast<long double>(c1[0])-a[0])-d1*(static_cast<long double>(c2[0])-a[0]))/denominator);
          if (!std::isfinite(out(i,axis)) || !std::isfinite(derivative(i,axis,0)) || !std::isfinite(derivative(i,axis,1)))
            throw std::invalid_argument("Nonfinite material transfer: panel="+chart->sourcePanel+
                                        " source_triangle="+std::to_string(chart->triangles[r(i)].sourceId)+
                                        " query="+std::to_string(i));
        }
      }
    }
    return py::make_tuple(mapped,bindings[0],bindings[1],bary,bindings[3],jacobian);
  }
  const std::string& panelId() const { return chart->panelId(); }
};

}  // namespace

void registerGeometryBindings(py::module_& module) {
  module.attr("GEOMETRY_API_VERSION") = 8;
  module.def("material_point_owner",&material::pointOwner,py::arg("source_panel_id"),py::arg("coordinates"),
             py::arg("indices"),py::arg("point"),py::arg("bound"));
  py::class_<material::Edges>(module,"MaterialEdges")
      .def(py::init<std::string,const Coordinates&,const Indices&>(),py::arg("source_panel_id"),py::arg("coordinates"),py::arg("indices"))
      .def("point_owner",&material::Edges::owner,py::arg("point"),py::arg("bound"))
      .def("segment_events",&material::Edges::events,py::arg("start"),py::arg("end"));
  py::class_<curve::Curve2D>(module,"Curve2D")
      .def(py::init<std::string,std::string,std::string,std::array<Point,4>,double>(),
           py::arg("source_panel_id"),py::arg("source_feature"),py::arg("kind"),py::arg("control_points"),py::arg("bulge")=0.)
      .def("interval_bounds", &curve::Curve2D::bounds,py::arg("intervals"),py::call_guard<py::gil_scoped_release>())
      .def("nearest_parameters",&curve::Curve2D::nearestParameters,py::arg("points"),py::call_guard<py::gil_scoped_release>())
      .def("refine_parameters", &curve::Curve2D::refine,py::arg("anchors"),py::arg("tolerance"),
           py::arg("length_limit"),py::arg("max_depth")=18,py::arg("max_samples")=65536,
           py::call_guard<py::gil_scoped_release>());
  module.def("prepare_domain", [](const std::string& panel, const Coordinates& uv,
      const std::vector<domain::Ring>& rings, const std::vector<std::string>& features, double tolerance) {
    if (uv.ndim()!=2 || uv.shape(1)!=2) throw std::invalid_argument("Domain coordinates must have shape (N,2)");
    std::vector<domain::Point> points; points.reserve(uv.shape(0)); auto u=uv.unchecked<2>();
    for (py::ssize_t i=0;i<uv.shape(0);++i) points.push_back({u(i,0),u(i,1)});
    domain::Prepared result;
    { py::gil_scoped_release release; result=domain::prepare(panel,points,rings,features,tolerance); }
    py::dict output;
    output["coordinates"]=result.points; output["mapping"]=result.mapping;
    output["representatives"]=result.representatives; output["rings"]=result.rings;
    output["triangles"]=result.triangles; output["normalizations"]=result.aliases;
    return output;
  }, py::arg("source_panel_id"),py::arg("coordinates"),py::arg("rings"),py::arg("source_features"),
     py::arg("normalization_bound")=1e-8);
  module.def("orientation_sign", [](const Point& a,const Point& b,const Point& c) {
    for (const auto& p:{a,b,c}) for (double v:p) if (!std::isfinite(v)) throw std::invalid_argument("Orientation coordinates must be finite");
    return domain::orient(a,b,c);
  });
  module.def("normalize_material", [](const std::string& panel,const Coordinates& uv,
      const std::vector<domain::Triangle>& triangles,const std::vector<int>& priorities,double tolerance) {
    if (uv.ndim()!=2 || uv.shape(1)!=2) throw std::invalid_argument("Material coordinates must have shape (N,2)");
    std::vector<Point> points; auto u=uv.unchecked<2>();
    for (py::ssize_t i=0;i<uv.shape(0);++i) points.push_back({u(i,0),u(i,1)});
    domain::Prepared result;
    { py::gil_scoped_release release; result=domain::weld(panel,points,triangles,priorities,tolerance); }
    py::dict output; output["coordinates"]=result.points; output["mapping"]=result.mapping;
    output["representatives"]=result.representatives; output["triangles"]=result.triangles;
    output["normalizations"]=result.aliases; return output;
  });
  py::class_<MaterialChart,std::shared_ptr<MaterialChart>>(module, "MaterialChart")
      .def(py::init<const std::string&, const Coordinates&, const Indices&, const Indices&>())
      .def("locate", &MaterialChart::locate)
      .def("bind", &MaterialChart::bind,py::arg("points"),py::arg("clearance_bound")=0.0)
      .def("validate_planar", &MaterialChart::validatePlanar, py::arg("max_pair_tests")=2000000, py::arg("max_witnesses")=16)
      .def_property_readonly("source_panel_id", &MaterialChart::panelId)
      .def_property_readonly("triangle_count", &MaterialChart::triangleCount);
  py::class_<MaterialTransfer>(module,"MaterialTransfer")
      .def(py::init<std::shared_ptr<MaterialChart>,const Coordinates&>())
      .def("map",&MaterialTransfer::map,py::arg("points"),py::arg("clearance_bound"),py::arg("extrapolate")=false)
      .def("validate_planar", &MaterialTransfer::validatePlanar, py::arg("max_pair_tests")=2000000, py::arg("max_witnesses")=16)
      .def_property_readonly("source_panel_id",&MaterialTransfer::panelId);
}
