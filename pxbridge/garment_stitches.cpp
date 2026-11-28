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

void Solver::closeStitchRoundoff() {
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
    if (closed != 0.f || seam.remaining != 0.f || seam.strength < 1.f ||
        length(x_[seam.a] - x_[seam.b]) >= 1.e-6f)
      continue;
    parent[root(seam.b)] = root(seam.a);
  }
  std::vector<std::vector<int>> groups(x_.size());
  for (int i = 0; i < static_cast<int>(x_.size()); ++i) groups[root(i)].push_back(i);
  for (const auto& group : groups) {
    if (group.size() < 2) continue;
    DVec3 position{};
    double mass = 0.;
    int pinned = -1;
    bool incompatible = false;
    for (int i : group) {
      if (w_[i] <= 0.f) {
        if (pinned >= 0 && length(x_[pinned] - x_[i]) > 0.f) incompatible = true;
        pinned = i;
        continue;
      }
      const double m = 1. / w_[i];
      mass += m;
      position = position + DVec3(x_[i]) * m;
    }
    if (incompatible) continue;
    if (pinned >= 0) {
      position = DVec3(x_[pinned]);
    } else {
      position = position * (1. / mass);
    }
    for (int i : group)
      if (w_[i] > 0.f) {
        x_[i] = position.single();
      }
  }
}

}  // namespace garment
