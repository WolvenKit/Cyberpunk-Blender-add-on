#include "garment_solver_bindings.h"

#include "garment_solver.h"

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <memory>
#include <mutex>
#include <limits>
#include <stdexcept>
#include <string>

namespace py = pybind11;
using namespace pybind11::literals;

namespace {

using FloatArray = py::array_t<float, py::array::c_style | py::array::forcecast>;
using IntArray = py::array;

void requireShape(const py::array& array, py::ssize_t columns, const char* what) {
  if (array.ndim() != 2 || array.shape(1) != columns) {
    throw std::invalid_argument(std::string(what) + " must be an (N, " + std::to_string(columns) + ") array");
  }
}

std::vector<garment::Vec3> points(const FloatArray& array, const char* what) {
  requireShape(array, 3, what);
  const auto view = array.unchecked<2>();
  std::vector<garment::Vec3> result(static_cast<std::size_t>(view.shape(0)));
  for (py::ssize_t i = 0; i < view.shape(0); ++i) result[i] = {view(i, 0), view(i, 1), view(i, 2)};
  return result;
}

py::array_t<int64_t, py::array::c_style | py::array::forcecast> integerArray(const IntArray& array) {
  if (array.dtype().kind() != 'i' && array.dtype().kind() != 'u')
    throw std::invalid_argument("particle and triangle indices must have integer dtype");
  return py::array_t<int64_t, py::array::c_style | py::array::forcecast>(array);
}

int checkedIndex(int64_t value) {
  if (value < 0 || value > std::numeric_limits<int>::max()) throw std::out_of_range("index outside native integer range");
  return static_cast<int>(value);
}

template <std::size_t N>
std::vector<std::array<int, N>> indices(const IntArray& array, const char* what) {
  requireShape(array, static_cast<py::ssize_t>(N), what);
  const auto converted = integerArray(array);
  const auto view = converted.unchecked<2>();
  std::vector<std::array<int, N>> result(static_cast<std::size_t>(view.shape(0)));
  for (py::ssize_t i = 0; i < view.shape(0); ++i) {
    for (std::size_t j = 0; j < N; ++j) result[i][j] = checkedIndex(view(i, static_cast<py::ssize_t>(j)));
  }
  return result;
}

std::vector<std::array<float, 2>> coordinates(const FloatArray& array, const char* what = "rest_uv") {
  requireShape(array, 2, what);
  const auto view = array.unchecked<2>();
  std::vector<std::array<float, 2>> result(static_cast<std::size_t>(view.shape(0)));
  for (py::ssize_t i = 0; i < view.shape(0); ++i) result[i] = {view(i, 0), view(i, 1)};
  return result;
}

struct BoundSolver {
  garment::Solver solver;
  mutable std::mutex mutex;
  BoundSolver(const std::vector<garment::Vec3>& positions, const std::vector<std::array<int, 3>>& triangles,
              const std::vector<std::array<float, 2>>& uv, float density)
      : solver(positions, triangles, uv, density) {}
};

std::vector<int> particleIds(const IntArray& particles) {
  if (particles.ndim() != 1) throw std::invalid_argument("particle indices must be a 1D array");
  const auto converted = integerArray(particles);
  const auto view = converted.unchecked<1>();
  std::vector<int> ids(static_cast<std::size_t>(view.shape(0)));
  for (py::ssize_t i = 0; i < view.shape(0); ++i) ids[i] = checkedIndex(view(i));
  return ids;
}

}  // namespace

void registerGarmentSolverBindings(py::module_& module) {
  module.attr("GARMENT_SOLVER_API_VERSION") = kGarmentSolverApiVersion;
  module.attr("GARMENT_SOLVER_NATIVE_REVISION") = kGarmentSolverNativeRevision;
  module.attr("GARMENT_SOLVER_STEAM_API_VERSION") = kGarmentSolverSteamApiVersion;
  module.attr("GARMENT_SOLVER_PARALLEL_COLLISION") = true;
  py::class_<garment::SolverSettings>(module, "GarmentSolverSettings", py::module_local())
      .def(py::init<>())
      .def_property(
          "gravity",
          [](const garment::SolverSettings& s) { return py::make_tuple(s.gravity.x, s.gravity.y, s.gravity.z); },
          [](garment::SolverSettings& s, const std::array<float, 3>& g) { s.gravity = {g[0], g[1], g[2]}; })
      .def_readwrite("substeps", &garment::SolverSettings::substeps)
      .def_readwrite("membrane_iterations", &garment::SolverSettings::membrane_iterations)
      .def_readwrite("sew_stiffness", &garment::SolverSettings::sew_stiffness)
      .def_readwrite("stiffness_damping", &garment::SolverSettings::stiffness_damping)
      .def_readwrite("profile_contacts", &garment::SolverSettings::profile_contacts)
      .def_readwrite("collision_threads", &garment::SolverSettings::collision_threads)
      .def_readwrite("damping", &garment::SolverSettings::damping)
      .def_readwrite("stretch_compliance", &garment::SolverSettings::stretch_compliance)
      .def_readwrite("bending_stiffness", &garment::SolverSettings::bending_stiffness)
      .def_readwrite("thickness", &garment::SolverSettings::thickness)
      .def_readwrite("friction_static", &garment::SolverSettings::friction_static)
      .def_readwrite("friction_kinetic", &garment::SolverSettings::friction_kinetic)
      .def_readwrite("sew_speed", &garment::SolverSettings::sew_speed)
      .def_readwrite("sew_rest", &garment::SolverSettings::sew_rest)
      .def_readwrite("attach_speed", &garment::SolverSettings::attach_speed)
      .def_readwrite("body_two_sided", &garment::SolverSettings::body_two_sided)
      .def_readwrite("self_collision", &garment::SolverSettings::self_collision)
      .def_readwrite("self_thickness", &garment::SolverSettings::self_thickness);

  py::class_<garment::SolverProfile>(module, "GarmentSolverProfile", py::module_local())
      .def_readonly("step_ms", &garment::SolverProfile::step_ms)
      .def_readonly("material_ms", &garment::SolverProfile::material_ms)
      .def_readonly("discovery_ms", &garment::SolverProfile::discovery_ms)
      .def_readonly("projection_ms", &garment::SolverProfile::projection_ms)
      .def_readonly("body_ms", &garment::SolverProfile::body_ms)
      .def_readonly("impact_ms", &garment::SolverProfile::impact_ms)
      .def_readonly("velocity_ms", &garment::SolverProfile::velocity_ms)
      .def_readonly("discovery_calls", &garment::SolverProfile::discovery_calls)
      .def_readonly("vertex_candidates", &garment::SolverProfile::vertex_candidates)
      .def_readonly("vertex_ccd_tests", &garment::SolverProfile::vertex_ccd_tests)
      .def_readonly("edge_candidates", &garment::SolverProfile::edge_candidates)
      .def_readonly("edge_ccd_tests", &garment::SolverProfile::edge_ccd_tests)
      .def_readonly("impact_passes", &garment::SolverProfile::impact_passes)
      .def_readonly("impact_vertex_skips", &garment::SolverProfile::impact_vertex_skips)
      .def_readonly("impact_edge_skips", &garment::SolverProfile::impact_edge_skips)
      .def_readonly("impact_triangle_skips", &garment::SolverProfile::impact_triangle_skips);
  py::class_<garment::SolverStats>(module, "GarmentSolverStats", py::module_local())
      .def_readonly("profile", &garment::SolverStats::profile)
      .def_readonly("seam_gap_mean", &garment::SolverStats::seam_gap_mean)
      .def_readonly("seam_gap_max", &garment::SolverStats::seam_gap_max)
      .def_readonly("seam_target_error_mean", &garment::SolverStats::seam_target_error_mean)
      .def_readonly("seam_target_error_max", &garment::SolverStats::seam_target_error_max)
      .def_readonly("material_edge_error_max", &garment::SolverStats::material_edge_error_max)
      .def_readonly("material_edge_a", &garment::SolverStats::material_edge_a)
      .def_readonly("material_edge_b", &garment::SolverStats::material_edge_b)
      .def_readonly("material_edge_rest", &garment::SolverStats::material_edge_rest)
      .def_readonly("material_edge_current", &garment::SolverStats::material_edge_current)
      .def_readonly("body_contacts", &garment::SolverStats::body_contacts)
      .def_readonly("continuous_hits", &garment::SolverStats::continuous_hits)
      .def_readonly("elapsed", &garment::SolverStats::elapsed)
      .def_readonly("self_contacts", &garment::SolverStats::self_contacts)
      .def_readonly("self_continuous_hits", &garment::SolverStats::self_continuous_hits)
      .def_readonly("attachment_error_max", &garment::SolverStats::attachment_error_max)
      .def_readonly("stretch_error_max", &garment::SolverStats::stretch_error_max);

  py::class_<BoundSolver>(module, "GarmentSolver", py::module_local())
      .def(py::init([](const FloatArray& positions, const IntArray& triangles, const FloatArray& rest_uv, float density) {
        return std::make_unique<BoundSolver>(points(positions, "positions"), indices<3>(triangles, "triangles"), coordinates(rest_uv), density);
      }), "positions"_a, "triangles"_a, "rest_uv"_a, "density"_a = 0.15f)
      .def_property("settings", [](const BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex);
        return s.solver.settings();
      }, [](BoundSolver& s, const garment::SolverSettings& settings) {
        std::lock_guard<std::mutex> lock(s.mutex);
        const auto before = s.solver.settings();
        s.solver.settings() = settings;
        try { s.solver.validateSettings(); }
        catch (...) { s.solver.settings() = before; throw; }
      })
      .def_property_readonly("stats", [](const BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex); return s.solver.stats();
      })
      .def("inspect_contacts", [](BoundSolver& s, std::uint64_t budget, std::size_t witness_limit) {
        garment::ContactAudit audit;
        { py::gil_scoped_release release; std::lock_guard<std::mutex> lock(s.mutex);
          audit=s.solver.inspectContacts(budget,witness_limit); }
        py::dict result;
        result["status"]=audit.violations ? "INVALID" : "INCOMPLETE";
        result["certified"]=false;
        result["scope"]="Floating-point snapshot witnesses with solver sewing exclusions; no robust 3D or enclosed avatar-volume proof";
        result["budget_complete"]=audit.budget_complete;
        result["tested_pairs"]=audit.tested_pairs;
        result["violations"]=audit.violations;
        py::list witnesses;
        for (const auto& w:audit.witnesses) { py::dict item;
          item["kind"]=w.kind;item["particles"]=w.particles;item["triangles"]=w.triangles;
          item["gap_m"]=w.gap;
          if (w.kind.find("CROSSING") != std::string::npos) item["intersection_span_m"]=w.clearance;
          else item["clearance_m"]=w.clearance;
          witnesses.append(item); }
        result["witnesses"]=witnesses;return result;
      }, "max_pair_tests"_a=250000, "max_witnesses"_a=32)
      .def_property_readonly("particle_count", [](const BoundSolver& s) { std::lock_guard<std::mutex> lock(s.mutex); return s.solver.particle_count(); })
      .def_property_readonly("stretch_count", [](const BoundSolver& s) { std::lock_guard<std::mutex> lock(s.mutex); return s.solver.stretch_count(); })
      .def_property_readonly("bending_count", [](const BoundSolver& s) { std::lock_guard<std::mutex> lock(s.mutex); return s.solver.bending_count(); })
      .def("set_body", [](BoundSolver& s, const FloatArray& vertices, const IntArray& triangles) {
        const auto v = points(vertices, "body vertices"); const auto t = indices<3>(triangles, "body triangles");
        std::lock_guard<std::mutex> lock(s.mutex); s.solver.setBody(v, t);
      }, "vertices"_a, "triangles"_a)
      .def("set_steam", [](BoundSolver& s, const FloatArray& scales) {
        const auto values = coordinates(scales, "Steam scales");
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.setSteamScales(values);
      }, "scales"_a, "Set (triangle_count, 2) natural warp/weft length ratios; 1 is untreated.")
      .def("update_steam", [](BoundSolver& s, const IntArray& triangles, const FloatArray& scales) {
        if (triangles.ndim() != 1) throw std::invalid_argument("Steam triangle indices must be a 1D array");
        const auto converted = integerArray(triangles);
        const auto view = converted.unchecked<1>();
        std::vector<int> ids(static_cast<std::size_t>(view.shape(0)));
        for (py::ssize_t i = 0; i < view.shape(0); ++i) ids[i] = checkedIndex(view(i));
        const auto values = coordinates(scales, "Steam scales");
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.updateSteamScales(ids, values);
      }, "triangles"_a, "scales"_a, "Replace selected triangle ratios atomically; 1 erases treatment.")
      .def("clear_steam", [](BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.clearSteam();
      })
      .def("set_steam_treatment", [](BoundSolver& s, const FloatArray& scales, const std::vector<float>& relaxation) {
        const auto values = coordinates(scales, "Steam scales");
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.setSteamTreatment(values, relaxation);
      }, "scales"_a, "relaxation"_a)
      .def("update_steam_treatment", [](BoundSolver& s, const IntArray& triangles, const FloatArray& scales,
                                        const std::vector<float>& relaxation) {
        const auto ids = particleIds(triangles);
        const auto values = coordinates(scales, "Steam scales");
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.updateSteamTreatment(ids, values, relaxation);
      }, "triangles"_a, "scales"_a, "relaxation"_a)
      .def("steam_scales", [](const BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex);
        const auto& values = s.solver.steamScales();
        py::array_t<float> result({static_cast<py::ssize_t>(values.size()), py::ssize_t(2)});
        auto view = result.mutable_unchecked<2>();
        for (std::size_t i = 0; i < values.size(); ++i) {
          view(i, 0) = values[i][0];
          view(i, 1) = values[i][1];
        }
        return result;
      })
      .def("set_fabrics", [](BoundSolver& s, const IntArray& triangle_fabrics, const FloatArray& fabrics) {
        if (triangle_fabrics.ndim() != 1) throw std::invalid_argument("triangle fabric indices must be a 1D array");
        const auto converted = integerArray(triangle_fabrics);
        const auto ids_view = converted.unchecked<1>();
        std::vector<int> ids(static_cast<std::size_t>(ids_view.shape(0)));
        for (py::ssize_t i = 0; i < ids_view.shape(0); ++i) ids[i] = checkedIndex(ids_view(i));
        requireShape(fabrics, 6, "fabrics");
        const auto view = fabrics.unchecked<2>();
        std::vector<garment::Fabric> list(static_cast<std::size_t>(view.shape(0)));
        for (py::ssize_t i = 0; i < view.shape(0); ++i)
          list[i] = {view(i, 0), view(i, 1), view(i, 2), view(i, 3), view(i, 4), view(i, 5)};
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.setFabrics(ids, list);
      }, "triangle_fabrics"_a, "fabrics"_a,
      "Per-triangle fabrics. fabrics is (M, 6): warp, weft and shear stiffness (N/m, inf for "
      "inextensible), bending stiffness (N*m), density (kg/m^2) and grain angle (radians from +u).")
      .def("clear_fabrics", [](BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.clearFabrics();
      })
      .def_property_readonly("uses_fabrics", [](const BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex);
        return s.solver.usesFabrics();
      })
      .def("set_sewing", [](BoundSolver& s, const IntArray& pairs,
                            const std::vector<float>& rest_lengths, const std::vector<float>& strength,
                            const std::vector<std::uint8_t>& folded, const IntArray& hinges,
                            const std::vector<std::uint8_t>& hinge_folded) {
        const auto data = indices<2>(pairs, "seam pairs");
        const auto topology = indices<4>(hinges, "authored seam hinges");
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.setSewing(data, rest_lengths, strength, folded, topology, hinge_folded);
      }, "pairs"_a, "rest_lengths"_a, "strength"_a, "folded"_a, "hinges"_a, "hinge_folded"_a,
      "Replace stitches and explicit hinge topology while preserving surviving pairs' approach progress.")
      .def("seam_hinge_topology", [](const BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex); return s.solver.seamHingeTopology();
      })
      .def("seam_support_counts", [](const BoundSolver& s, const IntArray& hinges) {
        const auto topology = indices<4>(hinges, "authored seam hinges");
        std::lock_guard<std::mutex> lock(s.mutex); return s.solver.seamSupportCounts(topology);
      }, "hinges"_a, "Return native triangle incidence for both edges of each authored seam interval.")
      .def("set_attachments", [](BoundSolver& s, const IntArray& particles, const FloatArray& targets,
                                 const std::vector<float>& compliance, const std::vector<float>& slack,
                                 const std::vector<float>& strength) {
        const auto ids = particleIds(particles); const auto pts = points(targets, "attachment targets");
        std::lock_guard<std::mutex> lock(s.mutex); s.solver.setAttachments(ids, pts, compliance, slack, strength);
      }, "particles"_a, "targets"_a, "compliance"_a = std::vector<float>{},
         "slack"_a = std::vector<float>{}, "strength"_a = std::vector<float>{})
      .def("update_attachment_targets", [](BoundSolver& s, const FloatArray& targets) {
        const auto pts = points(targets, "attachment targets");
        std::lock_guard<std::mutex> lock(s.mutex); s.solver.updateAttachmentTargets(pts);
      }, "targets"_a)
      .def("set_attachment_strengths", [](BoundSolver& s, const std::vector<float>& strength) {
        std::lock_guard<std::mutex> lock(s.mutex); s.solver.setAttachmentStrengths(strength);
      }, "strength"_a)
      .def("set_pinned", [](BoundSolver& s, const IntArray& particles) {
        const auto ids = particleIds(particles);
        std::lock_guard<std::mutex> lock(s.mutex); s.solver.setPinned(ids);
      }, "particles"_a)
      .def("set_positions", [](BoundSolver& s, const FloatArray& positions) {
        const auto pts = points(positions, "positions");
        std::lock_guard<std::mutex> lock(s.mutex); s.solver.setPositions(pts);
      }, "positions"_a)
      .def("set_velocities", [](BoundSolver& s, const FloatArray& velocities) {
        const auto pts = points(velocities, "velocities");
        std::lock_guard<std::mutex> lock(s.mutex); s.solver.setVelocities(pts);
      }, "velocities"_a)
      .def("edit_positions", [](BoundSolver& s, const FloatArray& positions, const FloatArray& velocities) {
        const auto pts = points(positions, "edited positions");
        const auto speeds = points(velocities, "edited velocities");
        std::lock_guard<std::mutex> lock(s.mutex);
        s.solver.editPositions(pts, speeds);
      }, "positions"_a, "velocities"_a)
      .def("step", [](BoundSolver& s, float dt, int steps) {
        if (steps < 1 || steps > 10000) throw std::invalid_argument("steps must be within 1..10000");
        py::gil_scoped_release release;
        std::lock_guard<std::mutex> lock(s.mutex);
        for (int i = 0; i < steps; ++i) s.solver.step(dt);
      }, "dt"_a, "steps"_a = 1)
      .def("velocities", [](const BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex);
        const auto& x = s.solver.velocities();
        py::array_t<float> result({static_cast<py::ssize_t>(x.size()), static_cast<py::ssize_t>(3)});
        auto view = result.mutable_unchecked<2>();
        for (std::size_t i = 0; i < x.size(); ++i) {
          view(i, 0) = x[i].x; view(i, 1) = x[i].y; view(i, 2) = x[i].z;
        }
        return result;
      })
      .def("positions", [](const BoundSolver& s) {
        std::lock_guard<std::mutex> lock(s.mutex);
        const auto& x = s.solver.positions();
        py::array_t<float> result({static_cast<py::ssize_t>(x.size()), static_cast<py::ssize_t>(3)});
        auto view = result.mutable_unchecked<2>();
        for (std::size_t i = 0; i < x.size(); ++i) {
          view(i, 0) = x[i].x; view(i, 1) = x[i].y; view(i, 2) = x[i].z;
        }
        return result;
      });
}
