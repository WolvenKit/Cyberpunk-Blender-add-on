#pragma once

#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "PxPhysicsAPI.h"

namespace pxbridge_detail
{
using namespace physx;

inline void requireFinite(float value, const char* name)
{
  if (!std::isfinite(value))
    throw py::value_error(std::string(name) + " must be finite");
}
inline void requireExact(const std::vector<float>& values, size_t expected,
                  const char* name)
{
  if (values.size() != expected)
    throw py::value_error(std::string(name) + " must contain exactly " +
                          std::to_string(expected) + " values");
  for (float value : values)
    requireFinite(value, name);
}
inline PxVec3 decodeVec3(const std::vector<float>& values, const char* name)
{
  requireExact(values, 3, name);
  return PxVec3(values[0], values[1], values[2]);
}
inline PxQuat decodeQuatValues(float x, float y, float z, float w,
                        const char* name)
{
  requireFinite(x, name);
  requireFinite(y, name);
  requireFinite(z, name);
  requireFinite(w, name);
  PxQuat q(x, y, z, w);
  const float magnitude = q.magnitudeSquared();
  if (!std::isfinite(magnitude) || magnitude <= 1.0e-12f)
    throw py::value_error(std::string(name) + " must be a nonzero quaternion");
  return q.getNormalized();
}
inline PxQuat decodeQuat(const std::vector<float>& values, const char* name)
{
  requireExact(values, 4, name);
  return decodeQuatValues(values[0], values[1], values[2], values[3], name);
}
inline PxTransform decodePose(const std::vector<float>& values, const char* name)
{
  requireExact(values, 7, name);
  requireFinite(values[0], name);
  requireFinite(values[1], name);
  requireFinite(values[2], name);
  return PxTransform(
    PxVec3(values[0], values[1], values[2]),
    decodeQuatValues(values[3], values[4], values[5], values[6], name));
}
// A shape's simulation and query filters as Cyberpunk filter data lays them out
struct ShapeFilter
{
  PxFilterData simulation;
  PxFilterData query;
};
inline ShapeFilter decodeShapeFilter(const py::handle& value, const char* message)
{
  // Shape definitions carry [simulationFilter mask1, simulationFilter mask2, queryFilter mask2, reserved].
  const auto words = value.cast<std::vector<uint64_t>>();
  if (words.size() != 4)
    throw py::value_error(message);
  ShapeFilter filter;
  filter.simulation.word0 = static_cast<PxU32>(words[0] & 0xFFFFFFFFull);
  filter.simulation.word1 = static_cast<PxU32>(words[0] >> 32);
  filter.simulation.word2 = static_cast<PxU32>(words[1] & 0xFFFFFFFFull);
  filter.simulation.word3 = static_cast<PxU32>(words[1] >> 32);
  filter.query.word2 = static_cast<PxU32>(words[2] & 0xFFFFFFFFull);
  filter.query.word3 = static_cast<PxU32>(words[2] >> 32);
  return filter;
}
inline uint64_t filterTypeMask(const PxFilterData& data)
{
  return static_cast<uint64_t>(data.word0) | (static_cast<uint64_t>(data.word1) << 32);
}
inline uint64_t filterCollisionMask(const PxFilterData& data)
{
  return static_cast<uint64_t>(data.word2) | (static_cast<uint64_t>(data.word3) << 32);
}

} // namespace pxbridge_detail
