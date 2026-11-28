#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace garment {
class ContactWorkers;

struct Vec3 {
  float x = 0.0f, y = 0.0f, z = 0.0f;
};

struct SolverSettings {
  Vec3 gravity{0.0f, 0.0f, -9.81f};
  int substeps = 12;
  // XPBD fabric constraint passes per substep. Multipliers persist across
  // passes within each substep.
  int membrane_iterations = 4;
  float sew_stiffness = 5000.0f;  // N/m per seam pair.
  // Fabric strain-rate damping with time constant beta. Removes elastic
  // spring-back while leaving rigid motion, bending and slow drape mostly intact.
  float stiffness_damping = 0.01f;  // beta, s.
  int collision_threads = 8;
  bool profile_contacts = false;
  float damping = 0.5f;               // Velocity damping rate in 1/s.
  float stretch_compliance = 0.0f;    // XPBD compliance of edge constraints, m/N.
  float bending_stiffness = 3.0e-4f;  // Plate bending stiffness D, N*m.
  float thickness = 0.004f;           // Distance kept between cloth and body, m.
  float friction_static = 0.6f;
  float friction_kinetic = 0.4f;
  float sew_speed = 0.5f;  // Rate a seam's target gap closes, m/s.
  float sew_rest = 0.0f;   // Final seam gap, m.
  bool body_two_sided = false;
  bool self_collision = false;
  float self_thickness = 0.004f;
  float attach_speed = 0.25f;  // Rate an attachment reels in, m/s.
};

// A woven fabric described in its grain frame
struct Fabric {
  // Membrane stiffnesses in N/m, tension per unit width per unit strain.
  // Infinity makes a direction inextensible and zero leaves it free.
  float warp_stiffness = std::numeric_limits<float>::infinity();
  float weft_stiffness = std::numeric_limits<float>::infinity();
  float shear_stiffness = std::numeric_limits<float>::infinity();
  float bending_stiffness = 3.0e-4f;  // Plate bending stiffness D, N*m.
  float density = 0.15f;              // kg/m^2.
  float grain_angle = 0.0f;  // Radians from the pattern's +u axis to the warp direction.
};

struct ContactWitness {
  std::string kind;
  std::array<int,4> particles;
  std::array<int,2> triangles;
  double gap, clearance;
};
struct ContactAudit {
  std::uint64_t tested_pairs = 0, violations = 0;
  bool budget_complete = true;
  std::vector<ContactWitness> witnesses;
};

struct SolverProfile {
  double step_ms = 0.;
  double material_ms = 0.;
  double discovery_ms = 0.;
  double projection_ms = 0.;
  double body_ms = 0.;
  double impact_ms = 0.;
  double velocity_ms = 0.;
  std::uint64_t discovery_calls = 0;
  std::uint64_t vertex_candidates = 0;
  std::uint64_t vertex_ccd_tests = 0;
  std::uint64_t edge_candidates = 0;
  std::uint64_t edge_ccd_tests = 0;
  std::uint64_t impact_passes = 0;
  std::uint64_t impact_vertex_skips = 0;
  std::uint64_t impact_edge_skips = 0;
  std::uint64_t impact_triangle_skips = 0;
};

struct SolverStats {
  SolverProfile profile;
  float seam_gap_mean = 0.0f;
  float seam_gap_max = 0.0f;
  float seam_target_error_mean = 0.0f;
  float seam_target_error_max = 0.0f;
  float material_edge_error_max = 0.0f;
  int material_edge_a = -1;
  int material_edge_b = -1;
  float material_edge_rest = 0.0f;
  float material_edge_current = 0.0f;
  int body_contacts = 0;
  int continuous_hits = 0;
  int self_contacts = 0;
  int self_continuous_hits = 0;
  float attachment_error_max = 0.0f;
  float stretch_error_max = 0.0f;
  double elapsed = 0.0;
};

// A triangle mesh BVH for closest-point, segment and broad-phase queries
class BodyMesh {
 public:
  enum class Feature { Face, Edge01, Edge12, Edge20, Vertex0, Vertex1, Vertex2 };
  struct Hit {
    Vec3 point;
    Vec3 normal;
    float distance = 0.0f;
    int triangle = -1;
    Feature feature = Feature::Face;
  };

  void build(const std::vector<Vec3>& vertices, const std::vector<std::array<int, 3>>& triangles,
             bool allow_degenerate = false);
  // Refits the BVH to moved vertices, or only its bounds for broad-phase queries
  void refit(const std::vector<Vec3>& vertices, bool bounds_only = false);
  // Refits only the BVH bounds, to cover the previous and current vertices for broad-phase queries
  void refitSwept(const std::vector<Vec3>& previous, const std::vector<Vec3>& current);
  void query(const Vec3& point, float radius, std::vector<int>& triangles) const;
  void queryBox(const Vec3& low, const Vec3& high, std::vector<int>& triangles) const;
  void querySegment(const Vec3& from, const Vec3& to, float radius, std::vector<int>& triangles) const;
  bool empty() const { return triangles_.empty(); }
  bool closest(const Vec3& point, float max_distance, Hit& hit) const;
  bool segment(const Vec3& from, const Vec3& to, Hit& hit) const;
  std::size_t triangle_count() const { return triangles_.size(); }
  const std::vector<Vec3>& vertices() const { return vertices_; }
  const std::vector<std::array<int,3>>& triangles() const { return triangles_; }

 private:
  struct Node {
    Vec3 lo, hi;
    int left = -1, right = -1, first = 0, count = 0;
  };
  int buildNode(int first, int count, std::vector<Vec3>& centroids);
  void updateNormals();
  Vec3 featureNormal(int triangle, Feature feature) const;
  std::vector<Vec3> vertices_;
  std::vector<std::array<int, 3>> triangles_;
  std::vector<Vec3> normals_, vertex_normals_, edge_normals_;
  std::vector<std::array<int, 3>> edge_indices_;
  bool surface_queries_valid_ = true;
  std::vector<int> order_;
  std::vector<Node> nodes_;
};

class Solver {
 public:
  // A cloth whose rest lengths, bending weights and masses come from its flat pattern
  Solver(const std::vector<Vec3>& positions, const std::vector<std::array<int, 3>>& triangles,
         const std::vector<std::array<float, 2>>& rest_uv, float density);

  SolverSettings& settings() { return settings_; }
  const SolverSettings& settings() const { return settings_; }
  const SolverStats& stats() const { return stats_; }

  void setBody(const std::vector<Vec3>& vertices, const std::vector<std::array<int, 3>>& triangles);
  // Sets the stitch pairs, keeping the approach progress of the pairs that remain
  void setSewing(const std::vector<std::array<int, 2>>& pairs, const std::vector<float>& rest_lengths = {},
                 const std::vector<float>& strength = {}, const std::vector<std::uint8_t>& folded = {},
                 const std::vector<std::array<int, 4>>& hinges = {},
                 const std::vector<std::uint8_t>& hinge_folded = {});
  // Each attachment reels its particle in to its target point
  void setAttachments(const std::vector<int>& particles, const std::vector<Vec3>& targets,
                      const std::vector<float>& compliance = {}, const std::vector<float>& slack = {},
                      const std::vector<float>& strength = {});
  void updateAttachmentTargets(const std::vector<Vec3>& targets);
  void setAttachmentStrengths(const std::vector<float>& strength);
  void setVelocities(const std::vector<Vec3>& velocities);
  void validateSettings() const;
  // Gives each triangle a fabric, whose grain-frame strain, mass and bending replace edge stretch
  void setFabrics(const std::vector<int>& triangle_fabric, const std::vector<Fabric>& fabrics);
  // Natural warp and weft length ratios per triangle, changing the rest metric but not the pattern or mass
  void setSteamScales(const std::vector<std::array<float, 2>>& scales);
  void updateSteamScales(const std::vector<int>& triangles, const std::vector<std::array<float, 2>>& scales);
  void clearSteam();
  const std::vector<std::array<float, 2>>& steamScales() const { return steam_scales_; }
  // Steam scales with a relaxation dose that drives temporary local wrinkle pressure
  void setSteamTreatment(const std::vector<std::array<float, 2>>& scales,
                         const std::vector<float>& relaxation);
  void updateSteamTreatment(const std::vector<int>& triangles,
                            const std::vector<std::array<float, 2>>& scales,
                            const std::vector<float>& relaxation);
  // Returns to edge stretch with the construction density and global bending, clearing Steam
  void clearFabrics();
  bool usesFabrics() const { return !membranes_.empty(); }
  void setPinned(const std::vector<int>& particles);
  void setPositions(const std::vector<Vec3>& positions);
  // Moves particles and sets their velocities, keeping sewing and attachment progress
  void editPositions(const std::vector<Vec3>& positions, const std::vector<Vec3>& velocities);

  ContactAudit inspectContacts(std::uint64_t budget, std::size_t witness_limit);
  void step(float dt);
  const std::vector<Vec3>& positions() const { return x_; }
  const std::vector<Vec3>& velocities() const { return v_; }
  std::size_t particle_count() const { return x_.size(); }
  std::size_t stretch_count() const { return stretch_.size(); }
  std::size_t bending_count() const { return bending_.size(); }
  std::vector<std::array<int, 6>> seamHingeTopology() const;
  std::vector<std::array<int, 2>> seamSupportCounts(const std::vector<std::array<int, 4>>& hinges) const;

 public:
  ~Solver();

 private:
  std::unique_ptr<ContactWorkers> contact_workers_;
  int active_worker_count_ = 0;
  void contactBatches(int size, int count, const std::function<void(int, int, int)>& task);
  struct BodyContact {
    std::array<Vec3, 2> normals;
    std::array<Vec3, 2> points;
    int count = 0;
  };
  struct Stretch {
    int a, b;
    float rest;
  };
  struct Bending {
    std::array<int, 4> v;
    std::array<float, 4> k;
    float weight;
    std::array<int, 2> faces;
  };
  // The hinge across an authored seam edge, which bends like the fabric around it once its stitches close
  struct SeamHinge {
    std::array<int, 6> v;
    std::array<float, 6> k;
    float weight;
    float edge;
    std::array<int, 2> faces;
    std::array<int, 2> stitches;
  };
  // A triangle's warp and weft weights, which give the deformation gradient's F*u and F*v from its corners
  struct Membrane {
    std::array<int, 3> v;
    std::array<float, 3> warp, weft;
    std::array<float, 3> base_warp, base_weft;
    float area;
    int fabric;
  };
  struct Seam {
    int a, b;
    float remaining;
    float rest_length = -1.0f;
    float strength = 1.0f;
    bool folded = false;
  };
  struct Attachment {
    int particle;
    Vec3 target;
    float remaining, compliance, slack, strength;
  };

  void substep(float dt);
  void solveStretch(float dt);
  void solveMembranes(float dt);
  void dampStrainRate(float dt);

  void assignMasses(const std::vector<float>& triangle_density);
  static void applySteamScale(Membrane& membrane, const std::array<float, 2>& scale);
  void solveBending(float dt);
  float bendingStiffness(const Bending& bending) const;
  float faceBendingStiffness(int first, int second) const;
  std::vector<SeamHinge> buildSeamHinges(const std::vector<Seam>& seams,
      const std::vector<std::array<int, 4>>& hinges, const std::vector<std::uint8_t>& folded) const;
  void solveSeams(float dt);
  void solveAttachments(float dt);
  struct ClothContact {
    std::array<int, 4> particles;
    std::array<float, 4> coefficients;
    Vec3 normal;
    float clearance;
    bool continuous;
    float time;
    bool edge;
  };
  float contactClearance(const ClothContact& contact) const;
  void updateContactFeature(ClothContact& contact) const;
  std::vector<ClothContact> cloth_contacts_;
  BodyMesh self_edge_body_;
  std::vector<std::unordered_map<int, float>> self_rest_distances_;
  std::vector<std::unordered_set<int>> stitched_partners_;
  bool excludedVertexContact(int particle, const std::array<int, 3>& triangle,
                             const std::array<float, 3>& bary, bool continuous = false) const;
  bool excludedEdgeContact(const Stretch& a, const Stretch& b, float s, float t,
                           bool continuous = false) const;
  float restDistance(int a, int b) const;
  std::vector<int> material_components_;
  void projectContactVelocities();
  void solveClothContacts(bool solve_positions = true, const std::vector<int>* impact_components = nullptr);
  void resolveRigidImpacts();
  void closeStitchRoundoff();
  void rebuildSelfExclusions();
  bool isFoldedPartnerVertexContact(int particle, const std::array<int, 3>& triangle,
                                    BodyMesh::Feature feature) const;
  void solveCollisions();
  void updateSeamStats();

  SolverSettings settings_;
  SolverStats stats_;
  std::vector<Vec3> x_, previous_, v_;
  // Self-contact pushes and tangential body repositioning excluded from velocity.
  std::vector<Vec3> contact_correction_;
  std::vector<BodyContact> body_contacts_;
  std::vector<float> w_, base_w_;
  std::vector<Stretch> stretch_;
  std::vector<Bending> bending_;
  std::vector<SeamHinge> seam_hinges_;
  std::map<std::pair<int, int>, std::pair<int, int>> boundary_edges_;
  std::map<std::pair<int, int>, int> edge_support_counts_;
  std::vector<Membrane> membranes_;
  std::vector<std::array<float, 3>> membrane_lambda_;  // Warp, weft and shear multipliers per triangle.
  std::vector<Fabric> fabrics_;
  std::vector<std::array<float, 2>> rest_uv_;
  std::vector<std::array<float, 2>> steam_scales_;
  std::vector<float> steam_relaxation_, steam_heat_;
  float density_ = 0.0f;
  std::vector<Seam> seams_;
  std::vector<Attachment> attachments_;
  BodyMesh body_, self_swept_body_;
  std::vector<std::array<int, 3>> triangles_;
  std::vector<std::unordered_set<int>> folded_seam_partners_;
  float self_exclusion_radius_ = -1.0f;
};

}  // namespace garment
