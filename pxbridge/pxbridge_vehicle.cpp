#include "pxbridge.h"
#include "pxbridge_detail.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <utility>

using namespace pybind11::literals;
using namespace pxbridge_detail;

// A vehicle's engine, gearbox, clutch and driven wheels, validated as one set
struct VehiclePowertrain
{
  float peakTorque = 0.0f;
  float maxOmega = 0.0f;
  float moi = 0.0f;
  float damping = 0.0f;
  float switchTime = 0.0f;
  float gearChangeCooldown = 0.0f;
  float clutchStrength = 0.0f;
  bool autoGears = true;
  std::vector<std::array<float, 2>> torqueCurve;
  std::vector<float> gearRatios;
  std::vector<float> gearTorqueMultipliers;
  std::vector<float> autoboxUpRatios;
  std::vector<float> autoboxDownRatios;
  std::vector<float> gearMinSpeeds;
  std::vector<float> gearMaxSpeeds;
  std::vector<float> gearMinEngineRpms;
  std::vector<float> gearMaxEngineRpms;
  std::vector<PxU32> drivenWheels;
};

namespace
{
constexpr PxU32 VEHICLE_QUERY_TAG_0 = 0x50584252u;
constexpr PxU32 VEHICLE_QUERY_TAG_1 = 0x49444745u;
constexpr PxU32 VEHICLE_QUERY_TAG_2 = 0x56454849u;
constexpr PxU32 VEHICLE_QUERY_TAG_3 = 0x434C4501u;
constexpr size_t VEHICLE_MAX_FORWARD_GEARS =
  PxVehicleGearsData::eGEARSRATIO_COUNT - PxVehicleGearsData::eFIRST;
constexpr size_t VEHICLE_MAX_GEAR_INPUT = 1u + VEHICLE_MAX_FORWARD_GEARS;

std::vector<float> dictVector(const py::dict& source, const char* key,
                              std::vector<float> fallback)
{
  py::str name(key);
  auto values = source.contains(name)
                  ? source[name].cast<std::vector<float>>()
                  : std::move(fallback);
  for (float value : values)
    requireFinite(value, key);
  return values;
}

float dictFloat(const py::dict& source, const char* key, float fallback)
{
  py::str name(key);
  const float value = source.contains(name) ? source[name].cast<float>() : fallback;
  requireFinite(value, key);
  return value;
}

bool dictBool(const py::dict& source, const char* key, bool fallback)
{
  py::str name(key);
  return source.contains(name) ? source[name].cast<bool>() : fallback;
}

std::string dictString(const py::dict& source, const char* key,
                       std::string fallback)
{
  py::str name(key);
  return source.contains(name) ? source[name].cast<std::string>()
                               : std::move(fallback);
}

std::array<float, 4> dictWheelValues(const py::dict& source,
                                     const char* vectorKey,
                                     const char* scalarKey,
                                     float fallback)
{
  const float scalar = dictFloat(source, scalarKey, fallback);
  std::array<float, 4> result{{scalar, scalar, scalar, scalar}};
  py::str name(vectorKey);
  if (!source.contains(name))
    return result;
  const auto values = source[name].cast<std::vector<float>>();
  requireExact(values, 4, vectorKey);
  for (float value : values)
    requireFinite(value, vectorKey);
  std::copy(values.begin(), values.end(), result.begin());
  return result;
}

std::array<float, 2> dictBikeValues(const py::dict& source,
                                    const char* vectorKey,
                                    const char* scalarKey,
                                    float fallback)
{
  const float scalar = dictFloat(source, scalarKey, fallback);
  std::array<float, 2> result{{scalar, scalar}};
  py::str name(vectorKey);
  if (!source.contains(name))
    return result;
  const auto values = source[name].cast<std::vector<float>>();
  requireExact(values, 2, vectorKey);
  for (float value : values)
    requireFinite(value, vectorKey);
  std::copy(values.begin(), values.end(), result.begin());
  return result;
}

std::vector<PxVec3> dictVec3Array(const py::dict& source, const char* key,
                                  size_t expected, const PxVec3& fallback)
{
  std::vector<PxVec3> result(expected, fallback);
  py::str name(key);
  if (!source.contains(name))
    return result;
  const auto values = source[name].cast<std::vector<std::vector<float>>>();
  if (values.size() != expected)
    throw py::value_error(
      std::string(key) + " must contain exactly " +
      std::to_string(expected) + " XYZ vectors");
  for (size_t index = 0; index < expected; ++index)
  {
    PxVec3 direction = decodeVec3(values[index], key);
    const float magnitude = direction.normalize();
    if (!std::isfinite(magnitude) || magnitude <= 1.0e-6f)
      throw py::value_error(std::string(key) + " vectors must be nonzero");
    result[index] = direction;
  }
  return result;
}

std::vector<std::array<float, 2>> dictCurve(const py::dict& source,
                                            const char* key)
{
  py::str name(key);
  if (!source.contains(name))
    return {};
  const auto values = source[name].cast<std::vector<std::vector<float>>>();
  if (values.size() < 2 || values.size() > 8)
    throw py::value_error(std::string(key) + " must contain two to eight points");
  std::vector<std::array<float, 2>> result;
  result.reserve(values.size());
  float previous = -PX_MAX_F32;
  for (const auto& value : values)
  {
    requireExact(value, 2, key);
    if (!std::isfinite(value[0]) || !std::isfinite(value[1]) ||
        value[0] <= previous)
      throw py::value_error(
        std::string(key) + " points must be finite and strictly increasing");
    result.push_back({{value[0], value[1]}});
    previous = value[0];
  }
  return result;
}

std::vector<std::array<float, 2>> dictDynamicCurve(const py::dict& source,
                                                   const char* key)
{
  py::str name(key);
  if (!source.contains(name))
    return {};
  const auto values = source[name].cast<std::vector<std::vector<float>>>();
  if (values.empty())
    return {};
  if (values.size() < 2 || values.size() > 64)
    throw py::value_error(std::string(key) + " must contain two to 64 points");
  std::vector<std::array<float, 2>> result;
  result.reserve(values.size());
  float previous = -PX_MAX_F32;
  for (const auto& value : values)
  {
    requireExact(value, 2, key);
    if (!std::isfinite(value[0]) || !std::isfinite(value[1]) ||
        value[0] <= previous)
      throw py::value_error(
        std::string(key) + " points must be finite and strictly increasing");
    result.push_back({{value[0], value[1]}});
    previous = value[0];
  }
  return result;
}

float evaluateCurve(const std::vector<std::array<float, 2>>& curve, float input,
                    float fallback)
{
  if (curve.empty())
    return fallback;
  if (input <= curve.front()[0])
    return curve.front()[1];
  for (size_t index = 1; index < curve.size(); ++index)
  {
    if (input <= curve[index][0])
    {
      const float span = curve[index][0] - curve[index - 1][0];
      const float alpha = (input - curve[index - 1][0]) / span;
      return curve[index - 1][1] + alpha *
        (curve[index][1] - curve[index - 1][1]);
    }
  }
  return curve.back()[1];
}

float proportionalClamp(float destA, float destB, float x, float a, float b)
{
  if (b < a)
    return proportionalClamp(destB, destA, x, b, a);
  if (x <= a)
    return destA;
  if (x >= b)
    return destB;
  return destA + (destB - destA) * (x - a) / (b - a);
}

PxQueryHitType::Enum vehicleQueryPreFilter(PxFilterData,
                                            PxFilterData shapeFilterData,
                                            const void*, PxU32,
                                            PxHitFlags&)
{
  const bool vehicleShape =
    shapeFilterData.word0 == VEHICLE_QUERY_TAG_0 &&
    shapeFilterData.word1 == VEHICLE_QUERY_TAG_1 &&
    shapeFilterData.word2 == VEHICLE_QUERY_TAG_2 &&
    shapeFilterData.word3 == VEHICLE_QUERY_TAG_3;
  return vehicleShape ? PxQueryHitType::eNONE : PxQueryHitType::eBLOCK;
}

PxFilterData vehicleQueryFilter()
{
  return PxFilterData(
    VEHICLE_QUERY_TAG_0,
    VEHICLE_QUERY_TAG_1,
    VEHICLE_QUERY_TAG_2,
    VEHICLE_QUERY_TAG_3);
}

PxVehiclePadSmoothingData vehicleSmoothing(float steerRiseRate,
                                           float steerFallRate)
{
  PxVehiclePadSmoothingData data = {
    {6.0f, 6.0f, 6.0f, steerRiseRate, steerRiseRate},
    {10.0f, 10.0f, 10.0f, steerFallRate, steerFallRate},
  };
  return data;
}

PxFixedSizeLookupTable<8> vehicleSteerTable(const std::array<PxF32, 16>& values,
                                            PxU32 count)
{
  return PxFixedSizeLookupTable<8>(const_cast<PxF32*>(values.data()), count);
}

struct PowertrainDefaults
{
  float peakTorque;
  float maxOmega;
  float switchTime;
};

VehiclePowertrain readPowertrain(const py::dict& params,
                                  const PowertrainDefaults& defaults,
                                  PxU32 wheelCount,
                                  const std::string& subject)
{
  VehiclePowertrain result;
  result.peakTorque = dictFloat(params, "engine_peak_torque", defaults.peakTorque);
  result.maxOmega = dictFloat(params, "engine_max_omega", defaults.maxOmega);
  result.moi = dictFloat(params, "engine_moi", 1.0f);
  result.damping = dictFloat(params, "engine_damping_rate", 0.15f);
  result.switchTime = dictFloat(params, "gear_switch_time", defaults.switchTime);
  result.gearChangeCooldown = dictFloat(params, "gear_change_cooldown", 0.0f);
  result.clutchStrength = dictFloat(params, "clutch_strength", 10.0f);
  result.autoGears = dictBool(params, "auto_gears", true);
  if (result.peakTorque <= 0.0f || result.maxOmega <= 0.0f ||
      result.moi <= 0.0f || result.damping < 0.0f ||
      result.switchTime < 0.0f || result.gearChangeCooldown < 0.0f ||
      result.clutchStrength <= 0.0f)
    throw py::value_error(
      (subject.empty() ? std::string("vehicle ") : subject) +
      "engine, gears, or clutch parameters are invalid");
  result.torqueCurve = dictCurve(params, "engine_torque_curve");
  for (const auto& point : result.torqueCurve)
    if (point[0] < 0.0f || point[0] > 1.0f || point[1] < 0.0f)
      throw py::value_error(
        subject + "engine_torque_curve values are outside the PhysX domain");

  result.gearRatios = dictVector(params, "gear_ratios", {});
  result.gearTorqueMultipliers = dictVector(params, "gear_torque_multipliers", {});
  result.autoboxUpRatios = dictVector(params, "autobox_up_ratios", {});
  result.autoboxDownRatios = dictVector(params, "autobox_down_ratios", {});
  result.gearMinSpeeds = dictVector(params, "gear_min_speeds", {});
  result.gearMaxSpeeds = dictVector(params, "gear_max_speeds", {});
  result.gearMinEngineRpms = dictVector(params, "gear_min_engine_rpms", {});
  result.gearMaxEngineRpms = dictVector(params, "gear_max_engine_rpms", {});
  const auto& ratios = result.gearRatios;
  if (!ratios.empty())
  {
    if (ratios.size() < 2 || ratios.size() > VEHICLE_MAX_GEAR_INPUT)
      throw py::value_error(
        subject + "gear_ratios must contain reverse and one to " +
        std::to_string(VEHICLE_MAX_FORWARD_GEARS) + " forward gears");
    if (ratios[0] >= 0.0f)
      throw py::value_error(subject + "reverse gear ratio must be negative");
    for (size_t i = 1; i < ratios.size(); ++i)
      if (ratios[i] <= 0.0f)
        throw py::value_error(subject + "forward gear ratios must be positive");
  }
  if (!result.gearTorqueMultipliers.empty() &&
      result.gearTorqueMultipliers.size() != ratios.size())
    throw py::value_error(subject + "gear_torque_multipliers must match gear_ratios");
  const size_t forwardGearCount = ratios.empty() ? 0 : ratios.size() - 1;
  if ((!result.autoboxUpRatios.empty() && result.autoboxUpRatios.size() != forwardGearCount) ||
      (!result.autoboxDownRatios.empty() && result.autoboxDownRatios.size() != forwardGearCount))
    throw py::value_error(subject + "autobox ratios must match the forward gear count");
  const bool hasCp77GearMap =
    !result.gearMinSpeeds.empty() || !result.gearMaxSpeeds.empty() ||
    !result.gearMinEngineRpms.empty() || !result.gearMaxEngineRpms.empty();
  if (hasCp77GearMap)
  {
    if (ratios.empty() || result.gearMinSpeeds.size() != ratios.size() ||
        result.gearMaxSpeeds.size() != ratios.size() ||
        result.gearMinEngineRpms.size() != ratios.size() ||
        result.gearMaxEngineRpms.size() != ratios.size())
      throw py::value_error(subject + "Cyberpunk gear mapping arrays must match gear_ratios");
    for (size_t i = 0; i < ratios.size(); ++i)
      if (result.gearMinSpeeds[i] < 0.0f ||
          result.gearMaxSpeeds[i] <= result.gearMinSpeeds[i] ||
          result.gearMinEngineRpms[i] < 0.0f ||
          result.gearMaxEngineRpms[i] <= result.gearMinEngineRpms[i])
        throw py::value_error(subject + "Cyberpunk gear mapping ranges are invalid");
  }

  const auto driven = params.contains("driven_wheel_indices")
    ? params["driven_wheel_indices"].cast<std::vector<int>>()
    : std::vector<int>();
  const bool bike = wheelCount == 2;
  if (driven.empty())
    throw py::value_error(bike
      ? "driven_wheel_indices must identify the driven bike wheel"
      : "driven_wheel_indices must identify at least one wheel");
  for (int index : driven)
  {
    if (index < 0 || static_cast<PxU32>(index) >= wheelCount)
      throw py::value_error(bike
        ? "driven_wheel_indices contains an invalid bike wheel index"
        : "driven_wheel_indices contains an invalid car wheel index");
    result.drivenWheels.push_back(static_cast<PxU32>(index));
  }
  return result;
}

PxVehicleEngineData powertrainEngine(const VehiclePowertrain& settings)
{
  PxVehicleEngineData engine;
  engine.mPeakTorque = settings.peakTorque;
  engine.mMaxOmega = settings.maxOmega;
  engine.mMOI = settings.moi;
  engine.mDampingRateFullThrottle = settings.damping;
  engine.mDampingRateZeroThrottleClutchEngaged = settings.damping;
  engine.mDampingRateZeroThrottleClutchDisengaged = settings.damping;
  if (!settings.torqueCurve.empty())
  {
    engine.mTorqueCurve.clear();
    for (const auto& point : settings.torqueCurve)
      engine.mTorqueCurve.addPair(point[0], point[1]);
  }
  return engine;
}

PxVehicleGearsData powertrainGears(const VehiclePowertrain& settings)
{
  PxVehicleGearsData gears;
  gears.mSwitchTime = settings.switchTime;
  const auto& ratios = settings.gearRatios;
  if (!ratios.empty())
  {
    gears.mFinalRatio = 1.0f;
    gears.mRatios[PxVehicleGearsData::eREVERSE] = ratios[0];
    gears.mRatios[PxVehicleGearsData::eNEUTRAL] = 0.0f;
    for (size_t i = 1; i < ratios.size(); ++i)
      gears.mRatios[PxVehicleGearsData::eFIRST + static_cast<PxU32>(i - 1)] =
        ratios[i];
    gears.mNbRatios = PxVehicleGearsData::eFIRST +
                      static_cast<PxU32>(ratios.size() - 1);
  }
  return gears;
}

PxVehicleAutoBoxData powertrainAutoBox(const VehiclePowertrain& settings)
{
  PxVehicleAutoBoxData autobox;
  const size_t forwardGearCount =
    settings.gearRatios.empty() ? 0 : settings.gearRatios.size() - 1;
  for (size_t i = 0; i < forwardGearCount; ++i)
  {
    const PxU32 gear = PxVehicleGearsData::eFIRST + static_cast<PxU32>(i);
    if (!settings.autoboxUpRatios.empty())
      autobox.mUpRatios[gear] = settings.autoboxUpRatios[i];
    if (!settings.autoboxDownRatios.empty())
      autobox.mDownRatios[gear] = settings.autoboxDownRatios[i];
  }
  return autobox;
}

PxVehicleClutchData powertrainClutch(const VehiclePowertrain& settings)
{
  PxVehicleClutchData clutch;
  clutch.mStrength = settings.clutchStrength;
  return clutch;
}

PxVehicleDifferential4WData carDifferential(const std::string& type)
{
  PxVehicleDifferential4WData differential;
  if (type == "AWD")
    differential.mType = PxVehicleDifferential4WData::eDIFF_TYPE_LS_4WD;
  else if (type == "FWD")
    differential.mType = PxVehicleDifferential4WData::eDIFF_TYPE_LS_FRONTWD;
  else if (type == "RWD")
    differential.mType = PxVehicleDifferential4WData::eDIFF_TYPE_LS_REARWD;
  else
    throw py::value_error("differential_type must be AWD, FWD, or RWD");
  return differential;
}

PxVehicleDifferentialNWData bikeDifferential(const std::string& type)
{
  if (type != "BIKE_RWD" && type != "BIKE_FWD")
    throw py::value_error("bike differential_type must be BIKE_RWD or BIKE_FWD");
  PxVehicleDifferentialNWData differential;
  differential.setDrivenWheel(0, type == "BIKE_FWD");
  differential.setDrivenWheel(1, type == "BIKE_RWD");
  return differential;
}

PxVehicleAckermannGeometryData carAckermann(float accuracy,
                                            const PxVec3* wheelCenters)
{
  const PxU32 frontLeft = PxVehicleDrive4WWheelOrder::eFRONT_LEFT;
  const PxU32 frontRight = PxVehicleDrive4WWheelOrder::eFRONT_RIGHT;
  const PxU32 rearLeft = PxVehicleDrive4WWheelOrder::eREAR_LEFT;
  const PxU32 rearRight = PxVehicleDrive4WWheelOrder::eREAR_RIGHT;
  PxVehicleAckermannGeometryData ackermann;
  ackermann.mAccuracy = accuracy;
  ackermann.mAxleSeparation =
    0.5f * (wheelCenters[frontLeft].y + wheelCenters[frontRight].y) -
    0.5f * (wheelCenters[rearLeft].y + wheelCenters[rearRight].y);
  ackermann.mFrontWidth = wheelCenters[frontRight].x - wheelCenters[frontLeft].x;
  ackermann.mRearWidth = wheelCenters[rearRight].x - wheelCenters[rearLeft].x;
  return ackermann;
}
// Sets a chassis's mass, inertia and centre of mass, from chassis_inertia when given, else from its shapes
void applyChassisMass(PxRigidDynamic& actor, float mass,
                      const PxVec3& centerOfMass, const py::dict& params,
                      bool bike)
{
  if (params.contains("chassis_inertia"))
  {
    const std::string name = bike ? "bike chassis inertia" : "chassis inertia";
    const PxVec3 chassisMoi = decodeVec3(
      params["chassis_inertia"].cast<std::vector<float>>(), name.c_str());
    if (chassisMoi.x <= 0.0f || chassisMoi.y <= 0.0f || chassisMoi.z <= 0.0f)
      throw py::value_error(name + " must be positive");
    actor.setMass(mass);
    actor.setMassSpaceInertiaTensor(chassisMoi);
    actor.setCMassLocalPose(PxTransform(centerOfMass));
    return;
  }
  const PxVec3 massLocalPose = centerOfMass;
  if (!PxRigidBodyExt::setMassAndUpdateInertia(actor, mass, &massLocalPose, false))
    throw std::runtime_error(
      std::string(bike ? "bike" : "vehicle") +
      " chassis mass properties could not be derived from collision geometry");
}
} // namespace

void VehicleSystem::setupVehicleBuffers(PxU32 wheelCount)
{
  if (mBatchQuery)
  {
    mBatchQuery->release();
    mBatchQuery = nullptr;
  }
  mRaycastResults.assign(wheelCount, PxRaycastQueryResult());
  mRaycastHits.assign(wheelCount, PxRaycastHit());
  mWheelQueryResults.assign(wheelCount, PxWheelQueryResult());

  PxBatchQueryDesc desc(wheelCount, 0, 0);
  desc.queryMemory.userRaycastResultBuffer = mRaycastResults.data();
  desc.queryMemory.userRaycastTouchBuffer = mRaycastHits.data();
  desc.queryMemory.raycastTouchBufferSize = wheelCount;
  desc.preFilterShader = vehicleQueryPreFilter;
  mBatchQuery = mCore.mScene->createBatchQuery(desc);
  if (!mBatchQuery)
    throw std::runtime_error("vehicle batch query creation failed");
  mVehicleWheelQueryResult.wheelQueryResults = mWheelQueryResults.data();
  mVehicleWheelQueryResult.nbWheelQueryResults = wheelCount;
}
void VehicleSystem::rebuildVehicleFrictionPairs()
{
  if (!mVehicle)
    return;
  std::vector<const PxMaterial*> materials;
  std::unordered_set<PxMaterial*> seen;
  auto append = [&](PxMaterial* material)
  {
    if (material && seen.insert(material).second)
      materials.push_back(material);
  };
  append(mCore.mMaterial);
  std::unordered_set<PxRigidActor*> actors;
  for (const auto& item : mCore.mActorMap)
  {
    PxRigidActor* actor = item.second;
    if (!actor || !actors.insert(actor).second)
      continue;
    const PxU32 shapeCount = actor->getNbShapes();
    std::vector<PxShape*> shapes(shapeCount);
    if (shapeCount)
      actor->getShapes(shapes.data(), shapeCount);
    for (PxShape* shape : shapes)
    {
      const PxU16 materialCount = shape->getNbMaterials();
      std::vector<PxMaterial*> shapeMaterials(materialCount);
      if (materialCount)
        shape->getMaterials(shapeMaterials.data(), materialCount);
      for (PxMaterial* material : shapeMaterials)
        append(material);
    }
  }
  if (materials.empty())
    throw std::runtime_error("vehicle friction table has no materials");
  if (materials.size() > 256u)
    throw std::runtime_error("vehicle friction table exceeds PhysX's 256-surface limit");
  if (mFrictionPairs)
    mFrictionPairs->release();
  const PxU32 count = static_cast<PxU32>(materials.size());
  mFrictionPairs =
    PxVehicleDrivableSurfaceToTireFrictionPairs::allocate(2, count);
  if (!mFrictionPairs)
    throw std::runtime_error("vehicle friction pair allocation failed");
  std::vector<PxVehicleDrivableSurfaceType> surfaceTypes(count);
  for (PxU32 i = 0; i < count; ++i)
    surfaceTypes[i].mType = i;
  mFrictionPairs->setup(2, count, materials.data(), surfaceTypes.data());
  for (PxU32 i = 0; i < count; ++i)
  {
    const float frontFriction = mCp77WheelSolverEnabled ? 0.0f : mVehicleTireFrictions[0];
    const float rearFriction = mCp77WheelSolverEnabled ? 0.0f : mVehicleTireFrictions[1];
    mFrictionPairs->setTypePairFriction(i, 0, frontFriction);
    mFrictionPairs->setTypePairFriction(i, 1, rearFriction);
  }
  mVehicleFrictionGeneration = mCore.mMaterialGeneration;
}
PxU32 VehicleSystem::addVehicleChassisShapes(
  PxRigidDynamic& actor, const py::dict& params,
  const PxFilterData& queryFilter)
{
  const py::str key("chassis_shapes");
  if (!params.contains(key))
    return 0;
  const py::list shapeList = params[key].cast<py::list>();
  if (shapeList.size() == 0)
    return 0;

  std::vector<PxBase*> resources;
  PxU32 created = 0;
  try
  {
    for (py::handle item : shapeList)
    {
      const py::dict shapeDef = py::reinterpret_borrow<py::dict>(item);
      const std::string type = shapeDef["type"].cast<std::string>();
      if (type == "TRIANGLE" || type == "HEIGHTFIELD")
        throw py::value_error(
          "dynamic vehicle chassis .phys supports primitive and convex shapes only");
      const std::string data = shapeDef["data"].cast<std::string>();
      const auto dims = shapeDef["dims"].cast<std::vector<float>>();
      const auto heightfieldScale = shapeDef.contains("heightfield_scale")
        ? shapeDef["heightfield_scale"].cast<std::vector<float>>()
        : std::vector<float>();
      const auto pos = shapeDef["pos"].cast<std::vector<float>>();
      const auto rot = shapeDef["rot"].cast<std::vector<float>>();
      const auto materialValues = shapeDef["mat"].cast<std::vector<float>>();
      requireExact(pos, 3, "vehicle chassis shape position");
      requireExact(rot, 4, "vehicle chassis shape rotation");
      requireExact(materialValues, 3, "vehicle chassis shape material");
      if (materialValues[0] < 0.0f || materialValues[1] < 0.0f ||
          materialValues[2] < 0.0f)
        throw py::value_error(
          "vehicle chassis shape material coefficients must be nonnegative");

      PxTransform geometryOffset(PxIdentity);
      PxGeometryHolder geometry = mCore.createGeometryHolder(
        type, data, dims, heightfieldScale, geometryOffset, resources);
      PxMaterial* material = mCore.mPhysics->createMaterial(
        materialValues[0], materialValues[1], materialValues[2]);
      if (!material)
        throw std::runtime_error("vehicle chassis shape material creation failed");
      PxShape* shape = PxRigidActorExt::createExclusiveShape(
        actor, geometry.any(), *material);
      material->release();
      if (!shape)
        throw std::runtime_error("vehicle chassis .phys shape creation failed");

      shape->setLocalPose(
        PxTransform(decodeVec3(pos, "vehicle chassis shape position"),
                    decodeQuat(rot, "vehicle chassis shape rotation")) *
        geometryOffset);
      if (shapeDef.contains("filter"))
      {
        shape->setSimulationFilterData(decodeShapeFilter(
          shapeDef["filter"], "vehicle chassis shape filter must contain four integers").simulation);
      }
      shape->setQueryFilterData(queryFilter);
      ++created;
    }
    for (PxBase* resource : resources)
      resource->release();
    return created;
  }
  catch (...)
  {
    for (PxBase* resource : resources)
      resource->release();
    throw;
  }
}
uint64_t VehicleSystem::buildVehicle(py::dict params)
{
  mCore.requireIdle("build_vehicle");
  const std::string vehicleKind = dictString(params, "vehicle_kind", "CAR");
  if (vehicleKind == "BIKE")
    return buildBike(std::move(params));
  if (vehicleKind != "CAR")
    throw py::value_error("vehicle_kind must be CAR or BIKE");
  const PxTransform pose = decodePose(
    dictVector(params, "pose", {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f}),
    "vehicle pose");
  const PxVec3 chassisDims = decodeVec3(
    dictVector(params, "chassis_dims", {2.0f, 4.5f, 1.2f}),
    "chassis dimensions");
  if (chassisDims.x <= 0.0f || chassisDims.y <= 0.0f || chassisDims.z <= 0.0f)
    throw py::value_error("chassis dimensions must be positive");
  const float chassisMass = dictFloat(params, "chassis_mass", 1500.0f);
  if (chassisMass <= 0.0f)
    throw py::value_error("chassis mass must be positive");
  const PxVec3 centerOfMass = decodeVec3(
    dictVector(params, "chassis_cm_offset", {0.0f, 0.0f, -0.25f}),
    "chassis center of mass");
  const auto wheelRadii = dictWheelValues(
    params, "wheel_radii", "wheel_radius", 0.45f);
  const auto wheelWidths = dictWheelValues(
    params, "wheel_widths", "wheel_width", 0.3f);
  const auto wheelMasses = dictWheelValues(
    params, "wheel_masses", "wheel_mass", 20.0f);
  for (PxU32 i = 0; i < 4; ++i)
  {
    if (wheelRadii[i] <= 0.0f || wheelWidths[i] <= 0.0f || wheelMasses[i] <= 0.0f)
      throw py::value_error("wheel dimensions and mass must be positive");
  }

  std::array<PxVec3, 4> wheelCenters;
  if (params.contains("wheel_centers"))
  {
    const auto values =
      params["wheel_centers"].cast<std::vector<std::vector<float>>>();
    if (values.size() != 4)
      throw py::value_error("wheel_centers must contain four XYZ vectors");
    for (size_t i = 0; i < 4; ++i)
      wheelCenters[i] = decodeVec3(values[i], "wheel center");
  }
  else
  {
    const float halfTrack = chassisDims.x * 0.45f;
    const float halfWheelbase = chassisDims.y * 0.38f;
    const float wheelZ = -chassisDims.z * 0.45f;
    wheelCenters = {
      PxVec3(-halfTrack, halfWheelbase, wheelZ),
      PxVec3( halfTrack, halfWheelbase, wheelZ),
      PxVec3(-halfTrack, -halfWheelbase, wheelZ),
      PxVec3( halfTrack, -halfWheelbase, wheelZ),
    };
  }

  const PxU32 frontLeft = PxVehicleDrive4WWheelOrder::eFRONT_LEFT;
  const PxU32 frontRight = PxVehicleDrive4WWheelOrder::eFRONT_RIGHT;
  const PxU32 rearLeft = PxVehicleDrive4WWheelOrder::eREAR_LEFT;
  const PxU32 rearRight = PxVehicleDrive4WWheelOrder::eREAR_RIGHT;
  const float frontAxle =
    0.5f * (wheelCenters[frontLeft].y + wheelCenters[frontRight].y);
  const float rearAxle =
    0.5f * (wheelCenters[rearLeft].y + wheelCenters[rearRight].y);
  const float axleSeparation = frontAxle - rearAxle;
  const float frontWidth =
    wheelCenters[frontRight].x - wheelCenters[frontLeft].x;
  const float rearWidth =
    wheelCenters[rearRight].x - wheelCenters[rearLeft].x;
  if (axleSeparation <= 1.0e-4f)
    throw py::value_error(
      "front axle must be ahead of rear axle; wheelbase=" +
      std::to_string(axleSeparation));
  if (frontWidth <= 1.0e-4f)
    throw py::value_error(
      "front-left wheel must be left of front-right wheel; front_track=" +
      std::to_string(frontWidth));
  if (rearWidth <= 1.0e-4f)
    throw py::value_error(
      "rear-left wheel must be left of rear-right wheel; rear_track=" +
      std::to_string(rearWidth));
  const float configuredWheelbase =
    dictFloat(params, "wheelbase", axleSeparation);
  const float configuredFrontTrack =
    dictFloat(params, "front_track", frontWidth);
  const float configuredRearTrack =
    dictFloat(params, "rear_track", rearWidth);
  if (std::fabs(configuredWheelbase - axleSeparation) > 1.0e-3f ||
      std::fabs(configuredFrontTrack - frontWidth) > 1.0e-3f ||
      std::fabs(configuredRearTrack - rearWidth) > 1.0e-3f)
    throw py::value_error("vehicle axle metrics do not match the supplied wheel centers");

  const float scalarWheelMoi = dictFloat(
    params, "wheel_moi", 0.5f * wheelMasses[0] * wheelRadii[0] * wheelRadii[0]);
  const auto wheelMoi = dictWheelValues(
    params, "wheel_moi_values", "wheel_moi", scalarWheelMoi);
  const auto wheelDamping = dictWheelValues(
    params, "wheel_damping_rates", "wheel_damping_rate", 0.25f);
  const auto brakeTorques = dictWheelValues(
    params, "brake_torques", "max_brake_torque", 1500.0f);
  std::array<float, 4> handbrakeFallback{{0.0f, 0.0f, 0.0f, 0.0f}};
  const float scalarHandbrake = dictFloat(params, "rear_handbrake_torque", 4000.0f);
  handbrakeFallback[2] = scalarHandbrake;
  handbrakeFallback[3] = scalarHandbrake;
  auto handbrakeTorques = handbrakeFallback;
  if (params.contains("handbrake_torques"))
  {
    const auto values = params["handbrake_torques"].cast<std::vector<float>>();
    requireExact(values, 4, "handbrake_torques");
    std::copy(values.begin(), values.end(), handbrakeTorques.begin());
  }
  std::array<float, 4> steerFallback{{
    dictFloat(params, "front_steer_angle", 0.6f),
    dictFloat(params, "front_steer_angle", 0.6f), 0.0f, 0.0f}};
  auto steerAngles = steerFallback;
  if (params.contains("steer_angles"))
  {
    const auto values = params["steer_angles"].cast<std::vector<float>>();
    requireExact(values, 4, "steer_angles");
    std::copy(values.begin(), values.end(), steerAngles.begin());
  }
  const auto maxCompressions = dictWheelValues(
    params, "suspension_compressions", "suspension_max_compression", 0.3f);
  const auto maxDroops = dictWheelValues(
    params, "suspension_droops", "suspension_max_droop", 0.1f);
  const auto springStrengths = dictWheelValues(
    params, "suspension_spring_strengths", "suspension_spring_strength", 35000.0f);
  const auto damperRates = dictWheelValues(
    params, "suspension_damper_rates", "suspension_damper_rate", 4500.0f);
  const auto suspensionDirections = dictVec3Array(
    params, "suspension_directions", 4, PxVec3(0.0f, 0.0f, -1.0f));
  const auto tireFrictions = dictWheelValues(
    params, "tire_frictions", "tire_friction", 1.0f);
  const auto tireLongitudinalStiffness = dictWheelValues(
    params, "tire_longitudinal_stiffnesses",
    "tire_longitudinal_stiffness", 1000.0f);
  const auto tireLateralStiffnessX = dictWheelValues(
    params, "tire_lateral_stiffness_x", "tire_lateral_stiffness_x_scalar", 2.0f);
  const auto tireLateralStiffnessY = dictWheelValues(
    params, "tire_lateral_stiffness_y", "tire_lateral_stiffness_y_scalar",
    0.3125f * (180.0f / PxPi));
  const auto antiRollStiffness = dictBikeValues(
    params, "anti_roll_stiffnesses", "anti_roll_stiffness", 0.0f);
  mVehicleTireFrictions = {{
    0.5f * (tireFrictions[0] + tireFrictions[1]),
    0.5f * (tireFrictions[2] + tireFrictions[3])}};
  for (PxU32 i = 0; i < 4; ++i)
  {
    if (wheelMoi[i] <= 0.0f || wheelDamping[i] < 0.0f ||
        brakeTorques[i] < 0.0f || handbrakeTorques[i] < 0.0f ||
        steerAngles[i] < 0.0f || maxCompressions[i] < 0.0f ||
        maxDroops[i] < 0.0f || springStrengths[i] <= 0.0f ||
        damperRates[i] < 0.0f || tireFrictions[i] < 0.0f ||
        tireLongitudinalStiffness[i] <= 0.0f ||
        tireLateralStiffnessX[i] <= 0.0f || tireLateralStiffnessY[i] <= 0.0f)
      throw py::value_error("vehicle wheel, suspension, and tire parameters are invalid");
  }
  if (antiRollStiffness[0] < 0.0f || antiRollStiffness[1] < 0.0f)
    throw py::value_error("vehicle anti-roll stiffness cannot be negative");
  const VehiclePowertrain powertrain =
    readPowertrain(params, {500.0f, 600.0f, 0.5f}, 4, "");
  const float ackermannAccuracy = dictFloat(params, "ackermann_accuracy", 1.0f);
  if (ackermannAccuracy < 0.0f || ackermannAccuracy > 1.0f)
    throw py::value_error("vehicle Ackermann accuracy must lie in [0, 1]");
  const PxVehicleDifferential4WData differential =
    carDifferential(dictString(params, "differential_type", "AWD"));
  const auto steerCurve = dictCurve(params, "steer_vs_speed");
  const float steerRiseRate = dictFloat(params, "steer_rise_rate", 2.5f);
  const float steerFallRate = dictFloat(params, "steer_fall_rate", 5.0f);
  if (steerRiseRate <= 0.0f || steerFallRate <= 0.0f)
    throw py::value_error("vehicle steering smoothing rates must be positive");

  cleanupVehicle();
  PxRigidDynamic* actor = mCore.mPhysics->createRigidDynamic(pose);
  if (!actor)
    throw std::runtime_error("vehicle actor creation failed");
  PxVehicleWheelsSimData* wheelsData = nullptr;
  bool sceneAdded = false;
  try
  {
    const PxFilterData nonDrivable = vehicleQueryFilter();
    for (PxU32 i = 0; i < 4; ++i)
    {
      PxShape* wheelShape = PxRigidActorExt::createExclusiveShape(
        *actor, PxSphereGeometry(wheelRadii[i]), *mCore.mMaterial);
      if (!wheelShape)
        throw std::runtime_error("vehicle wheel shape creation failed");
      wheelShape->setLocalPose(PxTransform(wheelCenters[i]));
      wheelShape->setFlag(PxShapeFlag::eSIMULATION_SHAPE, false);
      wheelShape->setQueryFilterData(nonDrivable);
    }
    const PxU32 chassisShapeCount =
      addVehicleChassisShapes(*actor, params, nonDrivable);
    if (chassisShapeCount == 0)
    {
      PxShape* chassisShape = PxRigidActorExt::createExclusiveShape(
        *actor, PxBoxGeometry(chassisDims * 0.5f), *mCore.mMaterial);
      if (!chassisShape)
        throw std::runtime_error("vehicle chassis shape creation failed");
      chassisShape->setQueryFilterData(nonDrivable);
    }

    applyChassisMass(*actor, chassisMass, centerOfMass, params, false);

    wheelsData = PxVehicleWheelsSimData::allocate(4);
    if (!wheelsData)
      throw std::runtime_error("vehicle wheels simulation allocation failed");
    PxF32 sprungMasses[4] = {};
    PxVehicleComputeSprungMasses(4, wheelCenters.data(), centerOfMass,
                                 chassisMass, 2, sprungMasses);
    for (PxU32 i = 0; i < 4; ++i)
    {
      PxVehicleWheelData wheel;
      wheel.mMass = wheelMasses[i];
      wheel.mMOI = wheelMoi[i];
      wheel.mRadius = wheelRadii[i];
      wheel.mWidth = wheelWidths[i];
      wheel.mDampingRate = wheelDamping[i];
      wheel.mMaxBrakeTorque = brakeTorques[i];
      wheel.mMaxHandBrakeTorque = handbrakeTorques[i];
      wheel.mMaxSteer = steerAngles[i];
      wheelsData->setWheelData(i, wheel);

      PxVehicleTireData tire;
      tire.mType = i < 2 ? 0 : 1;
      tire.mLongitudinalStiffnessPerUnitGravity = tireLongitudinalStiffness[i];
      tire.mLatStiffX = tireLateralStiffnessX[i];
      tire.mLatStiffY = tireLateralStiffnessY[i];
      wheelsData->setTireData(i, tire);

      PxVehicleSuspensionData suspension;
      suspension.mMaxCompression = maxCompressions[i];
      suspension.mMaxDroop = maxDroops[i];
      suspension.mSpringStrength = mCp77WheelSolverEnabled ? 1.0e-4f : springStrengths[i];
      suspension.mSpringDamperRate = mCp77WheelSolverEnabled ? 0.0f : damperRates[i];
      suspension.mSprungMass = sprungMasses[i];
      wheelsData->setSuspensionData(i, suspension);

      const PxVec3 offset = wheelCenters[i] - centerOfMass;
      wheelsData->setSuspTravelDirection(i, suspensionDirections[i]);
      wheelsData->setWheelCentreOffset(i, offset);
      wheelsData->setSuspForceAppPointOffset(
        i, PxVec3(offset.x, offset.y, -0.3f));
      wheelsData->setTireForceAppPointOffset(
        i, PxVec3(offset.x, offset.y, -0.3f));
      wheelsData->setSceneQueryFilterData(i, PxFilterData());
      wheelsData->setWheelShapeMapping(i, i);
    }

    if (!mCp77WheelSolverEnabled)
    {
      for (PxU32 axle = 0; axle < 2; ++axle)
      {
        PxVehicleAntiRollBarData antiRoll;
        antiRoll.mWheel0 = axle == 0 ? frontLeft : rearLeft;
        antiRoll.mWheel1 = axle == 0 ? frontRight : rearRight;
        antiRoll.mStiffness = antiRollStiffness[axle];
        wheelsData->addAntiRollBarData(antiRoll);
      }
    }

    PxVehicleDriveSimData4W driveData;
    driveData.setDiffData(differential);
    driveData.setEngineData(powertrainEngine(powertrain));
    driveData.setGearsData(powertrainGears(powertrain));
    driveData.setAutoBoxData(powertrainAutoBox(powertrain));
    driveData.setClutchData(powertrainClutch(powertrain));
    driveData.setAckermannGeometryData(
      carAckermann(ackermannAccuracy, wheelCenters.data()));

    mVehicle4W = PxVehicleDrive4W::allocate(4);
    if (!mVehicle4W)
      throw std::runtime_error("vehicle allocation failed");
    mVehicle4W->setup(mCore.mPhysics, actor, *wheelsData, driveData, 0);
    wheelsData->free();
    wheelsData = nullptr;
    mVehicle4W->setToRestState();
    mVehicle4W->mDriveDynData.forceGearChange(PxVehicleGearsData::eFIRST);
    mVehicle4W->mDriveDynData.setUseAutoGears(powertrain.autoGears);
    mVehicle = mVehicle4W;
    mDriveVehicle = mVehicle4W;
    mVehicleKind = VehicleKind::Car;
    mVehicleWheelCount = 4;
    configureCp77WheelSolver(
      params, std::vector<PxVec3>(wheelCenters.begin(), wheelCenters.end()),
      std::vector<float>(sprungMasses, sprungMasses + 4));

    adoptPowertrain(powertrain, wheelRadii.data());
    if (!steerCurve.empty())
    {
      mVehicleSteerValues.fill(PX_MAX_F32);
      for (size_t i = 0; i < steerCurve.size(); ++i)
      {
        if (steerCurve[i][0] < 0.0f || steerCurve[i][1] < 0.0f)
          throw py::value_error("steer_vs_speed values must be nonnegative");
        mVehicleSteerValues[i * 2] = steerCurve[i][0];
        mVehicleSteerValues[i * 2 + 1] = steerCurve[i][1];
      }
      mVehicleSteerPairCount = static_cast<PxU32>(steerCurve.size());
    }
    else
    {
      mVehicleSteerValues = {{
        0.0f, 0.75f, 5.0f, 0.75f, 30.0f, 0.125f, 120.0f, 0.1f}};
      mVehicleSteerPairCount = 4;
    }
    mVehicleSteerRiseRate = steerRiseRate;
    mVehicleSteerFallRate = steerFallRate;

    mVehicleActorHandle = reinterpret_cast<uint64_t>(actor);
    if (!mCore.mActorMap.emplace(mVehicleActorHandle, actor).second)
      throw std::runtime_error("vehicle actor handle collision");
    mCore.mScene->addActor(*actor);
    sceneAdded = true;
    ++mCore.mMaterialGeneration;
    rebuildVehicleFrictionPairs();
    setupVehicleBuffers(4);
    mVehicleInputs = PxVehicleDrive4WRawInputData();
    mVehicleInAir = true;
    if (params.contains("dynamic_state"))
      applyDynamicState(params["dynamic_state"].cast<py::dict>());
    return mVehicleActorHandle;
  }
  catch (...)
  {
    if (wheelsData)
      wheelsData->free();
    if (mBatchQuery)
    {
      mBatchQuery->release();
      mBatchQuery = nullptr;
    }
    if (mFrictionPairs)
    {
      mFrictionPairs->release();
      mFrictionPairs = nullptr;
    }
    if (mVehicle4W)
    {
      mVehicle4W->free();
      mVehicle4W = nullptr;
      mVehicle = nullptr;
      mDriveVehicle = nullptr;
    }
    if (mVehicleActorHandle)
      mCore.mActorMap.erase(mVehicleActorHandle);
    if (sceneAdded)
      mCore.mScene->removeActor(*actor);
    actor->release();
    mVehicleActorHandle = 0;
    mVehicleKind = VehicleKind::None;
    mVehicleWheelCount = 0;
    throw;
  }
}
uint64_t VehicleSystem::buildBike(py::dict params)
{
  const PxTransform pose = decodePose(
    dictVector(params, "pose", {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f}),
    "bike pose");
  const PxVec3 chassisDims = decodeVec3(
    dictVector(params, "chassis_dims", {0.7f, 2.1f, 1.1f}),
    "bike chassis dimensions");
  if (chassisDims.x <= 0.0f || chassisDims.y <= 0.0f || chassisDims.z <= 0.0f)
    throw py::value_error("bike chassis dimensions must be positive");
  const float chassisMass = dictFloat(params, "chassis_mass", 380.0f);
  if (chassisMass <= 0.0f)
    throw py::value_error("bike chassis mass must be positive");
  const PxVec3 centerOfMass = decodeVec3(
    dictVector(params, "chassis_cm_offset", {0.0f, 0.0f, -0.25f}),
    "bike center of mass");

  const auto wheelRadii = dictBikeValues(
    params, "wheel_radii", "wheel_radius", 0.32f);
  const auto wheelWidths = dictBikeValues(
    params, "wheel_widths", "wheel_width", 0.18f);
  const auto wheelMasses = dictBikeValues(
    params, "wheel_masses", "wheel_mass", 14.0f);
  std::array<PxVec3, 2> wheelCenters;
  if (params.contains("wheel_centers"))
  {
    const auto values =
      params["wheel_centers"].cast<std::vector<std::vector<float>>>();
    if (values.size() != 2)
      throw py::value_error("bike wheel_centers must contain front and rear XYZ vectors");
    wheelCenters[0] = decodeVec3(values[0], "front bike wheel center");
    wheelCenters[1] = decodeVec3(values[1], "rear bike wheel center");
  }
  else
  {
    const float halfWheelbase = chassisDims.y * 0.4f;
    const float wheelZ = -chassisDims.z * 0.45f;
    wheelCenters = {
      PxVec3(0.0f, halfWheelbase, wheelZ),
      PxVec3(0.0f, -halfWheelbase, wheelZ),
    };
  }
  const float wheelbase = wheelCenters[0].y - wheelCenters[1].y;
  if (wheelbase <= 1.0e-4f)
    throw py::value_error("front bike wheel must be ahead of the rear wheel");
  const float configuredWheelbase = dictFloat(params, "wheelbase", wheelbase);
  if (std::fabs(configuredWheelbase - wheelbase) > 1.0e-3f)
    throw py::value_error("bike wheelbase does not match the supplied wheel centers");

  const float scalarWheelMoi = dictFloat(
    params, "wheel_moi", 0.5f * wheelMasses[0] * wheelRadii[0] * wheelRadii[0]);
  const auto wheelMoi = dictBikeValues(
    params, "wheel_moi_values", "wheel_moi", scalarWheelMoi);
  const auto wheelDamping = dictBikeValues(
    params, "wheel_damping_rates", "wheel_damping_rate", 0.25f);
  const auto brakeTorques = dictBikeValues(
    params, "brake_torques", "max_brake_torque", 1200.0f);
  std::array<float, 2> handbrakeTorques{{
    0.0f, dictFloat(params, "rear_handbrake_torque", 3000.0f)}};
  if (params.contains("handbrake_torques"))
  {
    const auto values = params["handbrake_torques"].cast<std::vector<float>>();
    requireExact(values, 2, "handbrake_torques");
    std::copy(values.begin(), values.end(), handbrakeTorques.begin());
  }
  std::array<float, 2> steerAngles{{
    dictFloat(params, "front_steer_angle", 0.8f), 0.0f}};
  if (params.contains("steer_angles"))
  {
    const auto values = params["steer_angles"].cast<std::vector<float>>();
    requireExact(values, 2, "steer_angles");
    std::copy(values.begin(), values.end(), steerAngles.begin());
  }
  const auto maxCompressions = dictBikeValues(
    params, "suspension_compressions", "suspension_max_compression", 0.3f);
  const auto maxDroops = dictBikeValues(
    params, "suspension_droops", "suspension_max_droop", 0.1f);
  const auto springStrengths = dictBikeValues(
    params, "suspension_spring_strengths", "suspension_spring_strength", 30000.0f);
  const auto damperRates = dictBikeValues(
    params, "suspension_damper_rates", "suspension_damper_rate", 3500.0f);
  const auto suspensionDirections = dictVec3Array(
    params, "suspension_directions", 2, PxVec3(0.0f, 0.0f, -1.0f));
  const auto tireFrictions = dictBikeValues(
    params, "tire_frictions", "tire_friction", 1.0f);
  const auto tireLongitudinalStiffness = dictBikeValues(
    params, "tire_longitudinal_stiffnesses",
    "tire_longitudinal_stiffness", 1000.0f);
  const auto tireLateralStiffnessX = dictBikeValues(
    params, "tire_lateral_stiffness_x", "tire_lateral_stiffness_x_scalar", 2.0f);
  const auto tireLateralStiffnessY = dictBikeValues(
    params, "tire_lateral_stiffness_y", "tire_lateral_stiffness_y_scalar",
    0.3125f * (180.0f / PxPi));
  for (PxU32 i = 0; i < 2; ++i)
  {
    if (wheelRadii[i] <= 0.0f || wheelWidths[i] <= 0.0f ||
        wheelMasses[i] <= 0.0f || wheelMoi[i] <= 0.0f ||
        wheelDamping[i] < 0.0f || brakeTorques[i] < 0.0f ||
        handbrakeTorques[i] < 0.0f || steerAngles[i] < 0.0f ||
        maxCompressions[i] < 0.0f || maxDroops[i] < 0.0f ||
        springStrengths[i] <= 0.0f || damperRates[i] < 0.0f ||
        tireFrictions[i] < 0.0f || tireLongitudinalStiffness[i] <= 0.0f ||
        tireLateralStiffnessX[i] <= 0.0f || tireLateralStiffnessY[i] <= 0.0f)
      throw py::value_error("bike wheel, suspension, and tire parameters are invalid");
  }

  const VehiclePowertrain powertrain =
    readPowertrain(params, {175.0f, 680.0f, 0.4f}, 2, "bike ");
  const auto steerCurve = dictCurve(params, "steer_vs_speed");
  const float steerRiseRate = dictFloat(params, "steer_rise_rate", 2.5f);
  const float steerFallRate = dictFloat(params, "steer_fall_rate", 5.0f);
  if (steerRiseRate <= 0.0f || steerFallRate <= 0.0f)
    throw py::value_error("bike steering smoothing rates must be positive");
  const PxVehicleDifferentialNWData differential =
    bikeDifferential(dictString(params, "differential_type", "BIKE_RWD"));
  const auto tiltPid = dictVector(params, "bike_tilt_pid", {});
  requireExact(tiltPid, 3, "bike_tilt_pid");
  for (float value : tiltPid)
    if (value < 0.0f || !std::isfinite(value))
      throw py::value_error("bike_tilt_pid values must be finite and nonnegative");
  const float maxLean = dictFloat(params, "bike_max_lean_angle", 0.0f);
  const float tiltSpeed = dictFloat(params, "bike_tilt_speed", 0.0f);
  const float tiltReturnSpeed = dictFloat(params, "bike_tilt_return_speed", 0.0f);
  const auto speedToTilt = dictDynamicCurve(params, "bike_speed_to_tilt");
  const auto inputToTilt = dictDynamicCurve(params, "bike_input_to_tilt");
  const auto speedToTiltSpeed = dictDynamicCurve(params, "bike_speed_to_tilt_speed");
  if (maxLean <= 0.0f || maxLean >= PxHalfPi || tiltSpeed <= 0.0f ||
      tiltReturnSpeed <= 0.0f)
    throw py::value_error("bike lean parameters are invalid");
  if (speedToTilt.empty() || inputToTilt.empty() || speedToTiltSpeed.empty())
    throw py::value_error("bike lean curves must be resolved from the vehicle resources");
  for (const auto& point : inputToTilt)
    if (point[0] < 0.0f || point[1] < 0.0f)
      throw py::value_error("bike_input_to_tilt points must be nonnegative");
  for (const auto& point : speedToTiltSpeed)
    if (point[0] < 0.0f || point[1] < 0.0f)
      throw py::value_error("bike_speed_to_tilt_speed points must be nonnegative");

  cleanupVehicle();
  PxRigidDynamic* actor = mCore.mPhysics->createRigidDynamic(pose);
  if (!actor)
    throw std::runtime_error("bike actor creation failed");
  PxVehicleWheelsSimData* wheelsData = nullptr;
  bool sceneAdded = false;
  try
  {
    const PxFilterData nonDrivable = vehicleQueryFilter();
    for (PxU32 i = 0; i < 2; ++i)
    {
      PxShape* wheelShape = PxRigidActorExt::createExclusiveShape(
        *actor, PxSphereGeometry(wheelRadii[i]), *mCore.mMaterial);
      if (!wheelShape)
        throw std::runtime_error("bike wheel shape creation failed");
      wheelShape->setLocalPose(PxTransform(wheelCenters[i]));
      wheelShape->setFlag(PxShapeFlag::eSIMULATION_SHAPE, false);
      wheelShape->setQueryFilterData(nonDrivable);
    }
    const PxU32 chassisShapeCount =
      addVehicleChassisShapes(*actor, params, nonDrivable);
    if (chassisShapeCount == 0)
    {
      PxShape* chassisShape = PxRigidActorExt::createExclusiveShape(
        *actor, PxBoxGeometry(chassisDims * 0.5f), *mCore.mMaterial);
      if (!chassisShape)
        throw std::runtime_error("bike chassis shape creation failed");
      chassisShape->setQueryFilterData(nonDrivable);
    }

    applyChassisMass(*actor, chassisMass, centerOfMass, params, true);

    wheelsData = PxVehicleWheelsSimData::allocate(2);
    if (!wheelsData)
      throw std::runtime_error("bike wheels simulation allocation failed");
    const float frontOffset = wheelCenters[0].y - centerOfMass.y;
    const float rearOffset = wheelCenters[1].y - centerOfMass.y;
    float frontSprungMass = -chassisMass * rearOffset / (frontOffset - rearOffset);
    frontSprungMass = PxClamp(frontSprungMass, chassisMass * 0.05f, chassisMass * 0.95f);
    const std::array<float, 2> sprungMasses{{
      frontSprungMass, chassisMass - frontSprungMass}};
    for (PxU32 i = 0; i < 2; ++i)
    {
      PxVehicleWheelData wheel;
      wheel.mMass = wheelMasses[i];
      wheel.mMOI = wheelMoi[i];
      wheel.mRadius = wheelRadii[i];
      wheel.mWidth = wheelWidths[i];
      wheel.mDampingRate = wheelDamping[i];
      wheel.mMaxBrakeTorque = brakeTorques[i];
      wheel.mMaxHandBrakeTorque = handbrakeTorques[i];
      wheel.mMaxSteer = steerAngles[i];
      wheelsData->setWheelData(i, wheel);

      PxVehicleTireData tire;
      tire.mType = i;
      tire.mLongitudinalStiffnessPerUnitGravity = tireLongitudinalStiffness[i];
      tire.mLatStiffX = tireLateralStiffnessX[i];
      tire.mLatStiffY = tireLateralStiffnessY[i];
      wheelsData->setTireData(i, tire);

      PxVehicleSuspensionData suspension;
      suspension.mMaxCompression = maxCompressions[i];
      suspension.mMaxDroop = maxDroops[i];
      suspension.mSpringStrength = mCp77WheelSolverEnabled ? 1.0e-4f : springStrengths[i];
      suspension.mSpringDamperRate = mCp77WheelSolverEnabled ? 0.0f : damperRates[i];
      suspension.mSprungMass = sprungMasses[i];
      wheelsData->setSuspensionData(i, suspension);

      const PxVec3 offset = wheelCenters[i] - centerOfMass;
      wheelsData->setSuspTravelDirection(i, suspensionDirections[i]);
      wheelsData->setWheelCentreOffset(i, offset);
      wheelsData->setSuspForceAppPointOffset(i, PxVec3(offset.x, offset.y, -0.2f));
      wheelsData->setTireForceAppPointOffset(i, PxVec3(offset.x, offset.y, -0.2f));
      wheelsData->setSceneQueryFilterData(i, PxFilterData());
      wheelsData->setWheelShapeMapping(i, i);
    }

    PxVehicleDriveSimDataNW driveData;
    driveData.setDiffData(differential);
    driveData.setEngineData(powertrainEngine(powertrain));
    driveData.setGearsData(powertrainGears(powertrain));
    driveData.setAutoBoxData(powertrainAutoBox(powertrain));
    driveData.setClutchData(powertrainClutch(powertrain));

    mVehicleNW = PxVehicleDriveNW::allocate(2);
    if (!mVehicleNW)
      throw std::runtime_error("bike vehicle allocation failed");
    mVehicleNW->setup(mCore.mPhysics, actor, *wheelsData, driveData, 2);
    wheelsData->free();
    wheelsData = nullptr;
    mVehicleNW->setToRestState();
    mVehicleNW->mDriveDynData.forceGearChange(PxVehicleGearsData::eFIRST);
    mVehicleNW->mDriveDynData.setUseAutoGears(powertrain.autoGears);
    mVehicle = mVehicleNW;
    mDriveVehicle = mVehicleNW;
    mVehicleKind = VehicleKind::Bike;
    mVehicleWheelCount = 2;
    configureCp77WheelSolver(
      params, std::vector<PxVec3>(wheelCenters.begin(), wheelCenters.end()),
      std::vector<float>(sprungMasses.begin(), sprungMasses.end()));

    adoptPowertrain(powertrain, wheelRadii.data());
    if (!steerCurve.empty())
    {
      mVehicleSteerValues.fill(PX_MAX_F32);
      for (size_t i = 0; i < steerCurve.size(); ++i)
      {
        if (steerCurve[i][0] < 0.0f || steerCurve[i][1] < 0.0f)
          throw py::value_error("bike steer_vs_speed values must be nonnegative");
        mVehicleSteerValues[i * 2] = steerCurve[i][0];
        mVehicleSteerValues[i * 2 + 1] = steerCurve[i][1];
      }
      mVehicleSteerPairCount = static_cast<PxU32>(steerCurve.size());
    }
    else
    {
      mVehicleSteerValues = {{
        0.0f, 1.0f, 5.0f, 0.65f, 30.0f, 0.2f, 120.0f, 0.1f}};
      mVehicleSteerPairCount = 4;
    }
    mVehicleSteerRiseRate = steerRiseRate;
    mVehicleSteerFallRate = steerFallRate;
    mBikeInputs = PxVehicleDriveNWRawInputData();
    mBikeSteerInput = 0.0f;
    mBikeLeanIntegral = 0.0f;
    mBikeMaxLean = maxLean;
    mBikeLeanP = tiltPid[0];
    mBikeLeanI = tiltPid[1];
    mBikeLeanD = tiltPid[2];
    mBikeTiltSpeed = tiltSpeed;
    mBikeTiltReturnSpeed = tiltReturnSpeed;
    mBikeSpeedToTilt = speedToTilt;
    mBikeInputToTilt = inputToTilt;
    mBikeSpeedToTiltSpeed = speedToTiltSpeed;
    mVehicleTireFrictions = {{tireFrictions[0], tireFrictions[1]}};

    mVehicleActorHandle = reinterpret_cast<uint64_t>(actor);
    if (!mCore.mActorMap.emplace(mVehicleActorHandle, actor).second)
      throw std::runtime_error("bike actor handle collision");
    mCore.mScene->addActor(*actor);
    sceneAdded = true;
    ++mCore.mMaterialGeneration;
    rebuildVehicleFrictionPairs();
    setupVehicleBuffers(2);
    mVehicleInAir = true;
    if (params.contains("dynamic_state"))
      applyDynamicState(params["dynamic_state"].cast<py::dict>());
    return mVehicleActorHandle;
  }
  catch (...)
  {
    if (wheelsData)
      wheelsData->free();
    if (mBatchQuery)
    {
      mBatchQuery->release();
      mBatchQuery = nullptr;
    }
    if (mFrictionPairs)
    {
      mFrictionPairs->release();
      mFrictionPairs = nullptr;
    }
    if (mVehicleNW)
    {
      mVehicleNW->free();
      mVehicleNW = nullptr;
      mVehicle = nullptr;
      mDriveVehicle = nullptr;
    }
    if (mVehicleActorHandle)
      mCore.mActorMap.erase(mVehicleActorHandle);
    if (sceneAdded)
      mCore.mScene->removeActor(*actor);
    actor->release();
    mVehicleActorHandle = 0;
    mVehicleKind = VehicleKind::None;
    mVehicleWheelCount = 0;
    throw;
  }
}
void VehicleSystem::adoptPowertrain(const VehiclePowertrain& powertrain,
                                    const float* wheelRadii)
{
  mVehicleBasePeakTorque = powertrain.peakTorque;
  mVehicleAppliedTorqueMultiplier = -1.0f;
  mVehicleGearTorqueMultipliers = powertrain.gearTorqueMultipliers;
  if (mVehicleGearTorqueMultipliers.empty() && !powertrain.gearRatios.empty())
    mVehicleGearTorqueMultipliers.assign(powertrain.gearRatios.size(), 1.0f);
  mVehicleGearMinSpeeds = powertrain.gearMinSpeeds;
  mVehicleGearMaxSpeeds = powertrain.gearMaxSpeeds;
  mVehicleGearMinEngineRpms = powertrain.gearMinEngineRpms;
  mVehicleGearMaxEngineRpms = powertrain.gearMaxEngineRpms;
  mVehicleDrivenWheelIndices = powertrain.drivenWheels;
  mVehicleDriveWheelRadius = 0.0f;
  for (PxU32 index : mVehicleDrivenWheelIndices)
    mVehicleDriveWheelRadius += wheelRadii[index];
  mVehicleDriveWheelRadius /= static_cast<float>(mVehicleDrivenWheelIndices.size());

  // With the Cyberpunk gear ranges the gears are selected from ground speed
  // and drive-wheel slip (updateGameGearbox). The PhysX autobox reads only
  // engine speed, which follows a spinning wheel, and would shift up long
  // before the vehicle reaches the gear's speed range.
  mVehicleGameGearbox = powertrain.autoGears && !powertrain.gearMinSpeeds.empty();
  mVehicleGearChangeCooldown = powertrain.gearChangeCooldown;
  mVehicleGearCooldownRemaining = 0.0f;
  mVehicleGearChangePending = false;
  if (mDriveVehicle)
    mDriveVehicle->mDriveDynData.setUseAutoGears(
      powertrain.autoGears && !mVehicleGameGearbox);
}

py::dict VehicleSystem::dynamicState() const
{
  mCore.requireIdle("get_vehicle_dynamic_state");
  if (!mVehicle || !mDriveVehicle)
    throw std::runtime_error("no vehicle has been built");
  const PxRigidDynamic* actor = mVehicle->getRigidDynamicActor();
  const PxVec3 linear = actor->getLinearVelocity();
  const PxVec3 angular = actor->getAngularVelocity();
  std::vector<float> wheelSpeeds;
  std::vector<float> wheelAngles;
  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    wheelSpeeds.push_back(mVehicle->mWheelsDynData.getWheelRotationSpeed(i));
    wheelAngles.push_back(mVehicle->mWheelsDynData.getWheelRotationAngle(i));
  }
  const PxVehicleDriveDynData& drive = mDriveVehicle->mDriveDynData;
  std::vector<float> analogInputs;
  for (PxU32 i = 0; i < drive.getNbAnalogInput(); ++i)
    analogInputs.push_back(drive.getAnalogInput(i));
  // The wheel solver's history, in the order applyDynamicState reads it.
  std::vector<std::vector<float>> cp77Wheels;
  for (const Cp77WheelState& wheel : mCp77Wheels)
    cp77Wheels.push_back({
      wheel.previousCompression, wheel.compression, wheel.previousDampedForce,
      wheel.swayDisplacement, wheel.previousSwayDisplacement,
      wheel.extremeCompressionTimer, wheel.contactStrength,
      wheel.previousCompressionValid ? 1.0f : 0.0f,
      wheel.previousDampedForceValid ? 1.0f : 0.0f,
      wheel.previousSwayDisplacementValid ? 1.0f : 0.0f,
      wheel.inContact ? 1.0f : 0.0f});
  return py::dict(
    "wheel_count"_a = mVehicleWheelCount,
    "linear_velocity"_a = std::vector<float>{linear.x, linear.y, linear.z},
    "angular_velocity"_a = std::vector<float>{angular.x, angular.y, angular.z},
    "wheel_rotation_speeds"_a = wheelSpeeds,
    "wheel_rotation_angles"_a = wheelAngles,
    "engine_rotation_speed"_a = drive.getEngineRotationSpeed(),
    "current_gear"_a = drive.getCurrentGear(),
    "target_gear"_a = drive.getTargetGear(),
    "analog_inputs"_a = analogInputs,
    "in_air"_a = mVehicleInAir,
    "cp77_wheels"_a = cp77Wheels,
    "bike_steer_input"_a = mBikeSteerInput,
    "bike_lean_integral"_a = mBikeLeanIntegral);
}

void VehicleSystem::applyDynamicState(const py::dict& state)
{
  if (state["wheel_count"].cast<PxU32>() != mVehicleWheelCount)
    throw py::value_error("dynamic_state belongs to a vehicle with a different wheel count");
  PxRigidDynamic* actor = mVehicle->getRigidDynamicActor();
  actor->setLinearVelocity(decodeVec3(
    dictVector(state, "linear_velocity", {}), "dynamic_state linear velocity"));
  actor->setAngularVelocity(decodeVec3(
    dictVector(state, "angular_velocity", {}), "dynamic_state angular velocity"));
  const auto wheelSpeeds = dictVector(state, "wheel_rotation_speeds", {});
  const auto wheelAngles = dictVector(state, "wheel_rotation_angles", {});
  requireExact(wheelSpeeds, mVehicleWheelCount, "wheel_rotation_speeds");
  requireExact(wheelAngles, mVehicleWheelCount, "wheel_rotation_angles");
  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    mVehicle->mWheelsDynData.setWheelRotationSpeed(i, wheelSpeeds[i]);
    mVehicle->mWheelsDynData.setWheelRotationAngle(i, wheelAngles[i]);
  }
  PxVehicleDriveDynData& drive = mDriveVehicle->mDriveDynData;
  drive.setEngineRotationSpeed(dictFloat(state, "engine_rotation_speed", 0.0f));
  const PxU32 gearCount = mVehicle4W
    ? mVehicle4W->mDriveSimData.getGearsData().mNbRatios
    : mVehicleNW->mDriveSimData.getGearsData().mNbRatios;
  drive.forceGearChange(PxMin(state["current_gear"].cast<PxU32>(), gearCount - 1));
  drive.setTargetGear(PxMin(state["target_gear"].cast<PxU32>(), gearCount - 1));
  const auto analogInputs = dictVector(state, "analog_inputs", {});
  const PxU32 analogCount =
    PxMin(static_cast<PxU32>(analogInputs.size()), drive.getNbAnalogInput());
  for (PxU32 i = 0; i < analogCount; ++i)
    drive.setAnalogInput(i, analogInputs[i]);
  mVehicleInAir = dictBool(state, "in_air", mVehicleInAir);
  const auto cp77Wheels =
    state["cp77_wheels"].cast<std::vector<std::vector<float>>>();
  if (cp77Wheels.size() == mCp77Wheels.size())
  {
    for (size_t i = 0; i < cp77Wheels.size(); ++i)
    {
      const auto& values = cp77Wheels[i];
      requireExact(values, 11, "cp77_wheels");
      Cp77WheelState& wheel = mCp77Wheels[i];
      wheel.previousCompression = values[0];
      wheel.compression = values[1];
      wheel.previousDampedForce = values[2];
      wheel.swayDisplacement = values[3];
      wheel.previousSwayDisplacement = values[4];
      wheel.extremeCompressionTimer = values[5];
      wheel.contactStrength = values[6];
      wheel.previousCompressionValid = values[7] != 0.0f;
      wheel.previousDampedForceValid = values[8] != 0.0f;
      wheel.previousSwayDisplacementValid = values[9] != 0.0f;
      wheel.inContact = values[10] != 0.0f;
    }
  }
  mBikeSteerInput = dictFloat(state, "bike_steer_input", mBikeSteerInput);
  mBikeLeanIntegral = dictFloat(state, "bike_lean_integral", mBikeLeanIntegral);
}

void VehicleSystem::updateVehicleDynamics(py::dict params)
{
  mCore.requireIdle("update_vehicle_dynamics");
  if (!mVehicle || !mDriveVehicle)
    throw std::runtime_error("no vehicle has been built");

  const PxU32 wheelCount = mVehicleWheelCount;
  if (wheelCount == 0 || wheelCount != mVehicle->mWheelsSimData.getNbWheels())
    throw std::runtime_error("vehicle wheel state is inconsistent");

  auto wheelValues = [&](const char* key) {
    const auto values = dictVector(params, key, {});
    requireExact(values, wheelCount, key);
    return values;
  };
  auto centersValue = params.contains("wheel_centers")
    ? params["wheel_centers"].cast<std::vector<std::vector<float>>>()
    : std::vector<std::vector<float>>();
  if (centersValue.size() != wheelCount)
    throw py::value_error("wheel_centers must contain one XYZ vector per wheel");
  std::vector<PxVec3> wheelCenters(wheelCount);
  for (PxU32 i = 0; i < wheelCount; ++i)
    wheelCenters[i] = decodeVec3(centersValue[i], "wheel center");

  const PxVec3 centerOfMass = decodeVec3(
    dictVector(params, "chassis_cm_offset", {}), "chassis center of mass");
  const auto wheelRadii = wheelValues("wheel_radii");
  const auto wheelWidths = wheelValues("wheel_widths");
  const auto wheelMasses = wheelValues("wheel_masses");
  const auto wheelMoi = wheelValues("wheel_moi_values");
  const auto wheelDamping = wheelValues("wheel_damping_rates");
  const auto brakeTorques = wheelValues("brake_torques");
  const auto handbrakeTorques = wheelValues("handbrake_torques");
  const auto steerAngles = wheelValues("steer_angles");
  const auto maxCompressions = wheelValues("suspension_compressions");
  const auto maxDroops = wheelValues("suspension_droops");
  const auto springStrengths = wheelValues("suspension_spring_strengths");
  const auto damperRates = wheelValues("suspension_damper_rates");
  const auto suspensionDirections = dictVec3Array(
    params, "suspension_directions", wheelCount, PxVec3(0.0f, 0.0f, -1.0f));
  const auto tireFrictions = wheelValues("tire_frictions");
  const auto tireLongitudinalStiffness = wheelValues("tire_longitudinal_stiffnesses");
  const auto tireLateralStiffnessX = wheelValues("tire_lateral_stiffness_x");
  const auto tireLateralStiffnessY = wheelValues("tire_lateral_stiffness_y");
  const float steerRiseRate = dictFloat(params, "steer_rise_rate", mVehicleSteerRiseRate);
  const float steerFallRate = dictFloat(params, "steer_fall_rate", mVehicleSteerFallRate);
  if (steerRiseRate <= 0.0f || steerFallRate <= 0.0f)
    throw py::value_error("live steering smoothing rates must be positive");

  for (PxU32 i = 0; i < wheelCount; ++i)
  {
    if (wheelRadii[i] <= 0.0f || wheelWidths[i] <= 0.0f ||
        wheelMasses[i] <= 0.0f || wheelMoi[i] <= 0.0f ||
        wheelDamping[i] < 0.0f || brakeTorques[i] < 0.0f ||
        handbrakeTorques[i] < 0.0f || steerAngles[i] < 0.0f ||
        maxCompressions[i] < 0.0f || maxDroops[i] < 0.0f ||
        springStrengths[i] <= 0.0f || damperRates[i] < 0.0f ||
        tireFrictions[i] < 0.0f || tireLongitudinalStiffness[i] <= 0.0f ||
        tireLateralStiffnessX[i] <= 0.0f || tireLateralStiffnessY[i] <= 0.0f)
      throw py::value_error("live vehicle dynamics contain invalid wheel, suspension, or tire values");
  }

  float bikeMaxLean = mBikeMaxLean;
  std::vector<float> bikeTiltPid{mBikeLeanP, mBikeLeanI, mBikeLeanD};
  float bikeTiltSpeed = mBikeTiltSpeed;
  float bikeTiltReturnSpeed = mBikeTiltReturnSpeed;
  if (mVehicleKind == VehicleKind::Bike)
  {
    if (wheelCount != 2)
      throw std::runtime_error("bike live dynamics require two wheels");
    bikeMaxLean = dictFloat(params, "bike_max_lean_angle", mBikeMaxLean);
    bikeTiltPid = dictVector(
      params, "bike_tilt_pid", {mBikeLeanP, mBikeLeanI, mBikeLeanD});
    requireExact(bikeTiltPid, 3, "bike_tilt_pid");
    bikeTiltSpeed = dictFloat(params, "bike_tilt_speed", mBikeTiltSpeed);
    bikeTiltReturnSpeed = dictFloat(
      params, "bike_tilt_return_speed", mBikeTiltReturnSpeed);
    if (bikeMaxLean <= 0.0f || bikeMaxLean >= PxHalfPi ||
        bikeTiltSpeed <= 0.0f || bikeTiltReturnSpeed <= 0.0f ||
        bikeTiltPid[0] < 0.0f || bikeTiltPid[1] < 0.0f || bikeTiltPid[2] < 0.0f)
      throw py::value_error("bike live balance values are invalid");
  }
  else if (wheelCount != 4)
  {
    throw std::runtime_error("car live dynamics require four wheels");
  }

  // Everything is read and validated before the vehicle changes.
  const bool bike = mVehicleKind == VehicleKind::Bike;
  const bool liveMass = params.contains("chassis_mass");
  const float chassisMass = dictFloat(params, "chassis_mass", 0.0f);
  if (liveMass && chassisMass <= 0.0f)
    throw py::value_error("live chassis mass must be positive");
  std::optional<VehiclePowertrain> powertrain;
  if (params.contains("engine_peak_torque"))
    powertrain = bike
      ? readPowertrain(params, {175.0f, 680.0f, 0.4f}, 2, "bike ")
      : readPowertrain(params, {500.0f, 600.0f, 0.5f}, 4, "");
  std::optional<PxVehicleDifferential4WData> carDiff;
  std::optional<PxVehicleDifferentialNWData> bikeDiff;
  if (params.contains("differential_type"))
  {
    const std::string type = dictString(params, "differential_type", "");
    if (bike)
      bikeDiff = bikeDifferential(type);
    else
      carDiff = carDifferential(type);
  }
  float ackermannAccuracy = 0.0f;
  if (!bike)
  {
    ackermannAccuracy = dictFloat(
      params, "ackermann_accuracy",
      mVehicle4W->mDriveSimData.getAckermannGeometryData().mAccuracy);
    if (ackermannAccuracy < 0.0f || ackermannAccuracy > 1.0f)
      throw py::value_error("vehicle Ackermann accuracy must lie in [0, 1]");
  }

  PxRigidDynamic* actor = mVehicle->getRigidDynamicActor();
  if (!actor)
    throw std::runtime_error("vehicle actor is unavailable");
  if (liveMass)
  {
    applyChassisMass(*actor, chassisMass, centerOfMass, params, bike);
  }
  else
  {
    PxTransform cmPose = actor->getCMassLocalPose();
    cmPose.p = centerOfMass;
    actor->setCMassLocalPose(cmPose);
  }

  std::vector<PxF32> sprungMasses(wheelCount, 0.0f);
  PxVehicleComputeSprungMasses(
    wheelCount, wheelCenters.data(), centerOfMass, actor->getMass(), 2,
    sprungMasses.data());
  configureCp77WheelSolver(params, wheelCenters, sprungMasses);

  const PxU32 shapeCount = actor->getNbShapes();
  std::vector<PxShape*> shapes(shapeCount);
  if (shapeCount)
    actor->getShapes(shapes.data(), shapeCount);

  for (PxU32 i = 0; i < wheelCount; ++i)
  {
    PxVehicleWheelData wheel = mVehicle->mWheelsSimData.getWheelData(i);
    wheel.mMass = wheelMasses[i];
    wheel.mMOI = wheelMoi[i];
    wheel.mRadius = wheelRadii[i];
    wheel.mWidth = wheelWidths[i];
    wheel.mDampingRate = wheelDamping[i];
    wheel.mMaxBrakeTorque = brakeTorques[i];
    wheel.mMaxHandBrakeTorque = handbrakeTorques[i];
    wheel.mMaxSteer = steerAngles[i];
    mVehicle->mWheelsSimData.setWheelData(i, wheel);

    PxVehicleSuspensionData suspension =
      mVehicle->mWheelsSimData.getSuspensionData(i);
    suspension.mMaxCompression = maxCompressions[i];
    suspension.mMaxDroop = maxDroops[i];
    suspension.mSpringStrength = mCp77WheelSolverEnabled ? 1.0e-4f : springStrengths[i];
    suspension.mSpringDamperRate = mCp77WheelSolverEnabled ? 0.0f : damperRates[i];
    suspension.mSprungMass = sprungMasses[i];
    mVehicle->mWheelsSimData.setSuspensionData(i, suspension);
    mVehicle->mWheelsSimData.setSuspTravelDirection(i, suspensionDirections[i]);

    PxVehicleTireData tire = mVehicle->mWheelsSimData.getTireData(i);
    tire.mLongitudinalStiffnessPerUnitGravity = tireLongitudinalStiffness[i];
    tire.mLatStiffX = tireLateralStiffnessX[i];
    tire.mLatStiffY = tireLateralStiffnessY[i];
    mVehicle->mWheelsSimData.setTireData(i, tire);

    const PxVec3 offset = wheelCenters[i] - centerOfMass;
    mVehicle->mWheelsSimData.setWheelCentreOffset(i, offset);
    const float forceHeight = mVehicleKind == VehicleKind::Bike ? -0.2f : -0.3f;
    const PxVec3 forceOffset(offset.x, offset.y, forceHeight);
    mVehicle->mWheelsSimData.setSuspForceAppPointOffset(i, forceOffset);
    mVehicle->mWheelsSimData.setTireForceAppPointOffset(i, forceOffset);

    const PxI32 shapeIndex = mVehicle->mWheelsSimData.getWheelShapeMapping(i);
    if (shapeIndex >= 0 && static_cast<PxU32>(shapeIndex) < shapeCount &&
        shapes[shapeIndex]->getGeometryType() == PxGeometryType::eSPHERE)
      shapes[shapeIndex]->setGeometry(PxSphereGeometry(wheelRadii[i]));
  }

  if (!mCp77WheelSolverEnabled && mVehicleKind == VehicleKind::Car &&
      params.contains("anti_roll_stiffnesses"))
  {
    const auto antiRollStiffness = dictVector(params, "anti_roll_stiffnesses", {});
    requireExact(antiRollStiffness, 2, "anti_roll_stiffnesses");
    for (float value : antiRollStiffness)
      if (value < 0.0f)
        throw py::value_error("anti_roll_stiffnesses cannot contain negative values");
    const PxU32 frontLeft = PxVehicleDrive4WWheelOrder::eFRONT_LEFT;
    const PxU32 frontRight = PxVehicleDrive4WWheelOrder::eFRONT_RIGHT;
    const PxU32 rearLeft = PxVehicleDrive4WWheelOrder::eREAR_LEFT;
    const PxU32 rearRight = PxVehicleDrive4WWheelOrder::eREAR_RIGHT;
    for (PxU32 axle = 0; axle < 2; ++axle)
    {
      PxVehicleAntiRollBarData antiRoll;
      antiRoll.mWheel0 = axle == 0 ? frontLeft : rearLeft;
      antiRoll.mWheel1 = axle == 0 ? frontRight : rearRight;
      antiRoll.mStiffness = antiRollStiffness[axle];
      mVehicle->mWheelsSimData.addAntiRollBarData(antiRoll);
    }
  }

  mVehicleSteerRiseRate = steerRiseRate;
  mVehicleSteerFallRate = steerFallRate;

  PxVehicleDriveSimData& driveData = mVehicle4W
    ? static_cast<PxVehicleDriveSimData&>(mVehicle4W->mDriveSimData)
    : static_cast<PxVehicleDriveSimData&>(mVehicleNW->mDriveSimData);
  if (powertrain)
  {
    const PxVehicleGearsData gears = powertrainGears(*powertrain);
    driveData.setEngineData(powertrainEngine(*powertrain));
    driveData.setGearsData(gears);
    driveData.setAutoBoxData(powertrainAutoBox(*powertrain));
    driveData.setClutchData(powertrainClutch(*powertrain));
    PxVehicleDriveDynData& drive = mDriveVehicle->mDriveDynData;
    drive.setUseAutoGears(powertrain->autoGears);
    if (drive.getCurrentGear() >= gears.mNbRatios ||
        drive.getTargetGear() >= gears.mNbRatios)
      drive.forceGearChange(gears.mNbRatios - 1);
    adoptPowertrain(*powertrain, wheelRadii.data());
  }
  if (carDiff)
    mVehicle4W->mDriveSimData.setDiffData(*carDiff);
  if (bikeDiff)
    mVehicleNW->mDriveSimData.setDiffData(*bikeDiff);
  if (!bike)
    mVehicle4W->mDriveSimData.setAckermannGeometryData(
      carAckermann(ackermannAccuracy, wheelCenters.data()));

  if (mVehicleKind == VehicleKind::Bike)
  {
    mVehicleTireFrictions = {{tireFrictions[0], tireFrictions[1]}};
    mBikeMaxLean = bikeMaxLean;
    mBikeLeanP = bikeTiltPid[0];
    mBikeLeanI = bikeTiltPid[1];
    mBikeLeanD = bikeTiltPid[2];
    mBikeTiltSpeed = bikeTiltSpeed;
    mBikeTiltReturnSpeed = bikeTiltReturnSpeed;
  }
  else
  {
    mVehicleTireFrictions = {{
      0.5f * (tireFrictions[0] + tireFrictions[1]),
      0.5f * (tireFrictions[2] + tireFrictions[3])}};
  }

  rebuildVehicleFrictionPairs();
  actor->wakeUp();
}
void VehicleSystem::cleanupVehicle()
{
  if (mBatchQuery)
  {
    mBatchQuery->release();
    mBatchQuery = nullptr;
  }
  if (mFrictionPairs)
  {
    mFrictionPairs->release();
    mFrictionPairs = nullptr;
  }
  if (mVehicle)
  {
    PxRigidDynamic* actor = mVehicle->getRigidDynamicActor();
    if (mVehicle4W)
      mVehicle4W->free();
    else if (mVehicleNW)
      mVehicleNW->free();
    mVehicle = nullptr;
    mDriveVehicle = nullptr;
    mVehicle4W = nullptr;
    mVehicleNW = nullptr;
    if (actor)
    {
      if (mCore.mScene)
        mCore.mScene->removeActor(*actor);
      mCore.mActorMap.erase(reinterpret_cast<uint64_t>(actor));
      actor->release();
    }
  }
  mVehicleActorHandle = 0;
  mVehicleKind = VehicleKind::None;
  mVehicleWheelCount = 0;
  mVehicleFrictionGeneration = 0;
  mRaycastResults.clear();
  mRaycastHits.clear();
  mWheelQueryResults.clear();
  mVehicleWheelQueryResult = {};
  mVehicleInAir = true;
  mVehicleSdkLinearVelocityDelta = PxVec3(0.0f);
  mVehicleSdkAngularVelocityDelta = PxVec3(0.0f);
  mVehicleBasePeakTorque = 0.0f;
  mVehicleAppliedTorqueMultiplier = -1.0f;
  mVehicleGearTorqueMultipliers.clear();
  mVehicleGearMinSpeeds.clear();
  mVehicleGearMaxSpeeds.clear();
  mVehicleGearMinEngineRpms.clear();
  mVehicleGearMaxEngineRpms.clear();
  mVehicleDrivenWheelIndices.clear();
  mVehicleDriveWheelRadius = 0.0f;
  mVehicleGameGearbox = false;
  mVehicleGearChangeCooldown = 0.0f;
  mVehicleGearCooldownRemaining = 0.0f;
  mVehicleGearChangePending = false;
  mVehicleGearboxGasInput = 0.0f;
  mVehicleGearboxReverseInput = 0.0f;
  mCp77Wheels.clear();
  mCp77Axles = {};
  mCp77AntiSwaybarDampingScalar = 1.0f;
  mCp77ContactIncreaseTime = 0.1f;
  mCp77ContactDecreaseTime = 0.1f;
  mCp77TurningRollFactor = 1.0f;
  mCp77TurningRollWeakContactMul = 1.0f;
  mCp77TurningRollWeakContactThresholdMin = 0.9f;
  mCp77TurningRollWeakContactThresholdMax = 0.6f;
  mCp77SlipRatioMinSpeedThreshold = -1.0f;
  mCp77SlipRatioCurveScale = 1.0f;
  mCp77SlipAngleMinSpeedThreshold = -1.0f;
  mCp77SlipAngleCurveScale = 1.0f;
  mCp77SurfaceFrictionLongMultiplier = 1.0f;
  mCp77SurfaceFrictionLateralMultiplier = 1.0f;
  mCp77RollingResistanceFactor = 0.0095f;
  mCp77LongTractionFront.clear();
  mCp77LongTractionRear.clear();
  mCp77LatTractionFront.clear();
  mCp77LatTractionRear.clear();
  mCp77LongToLatFront.clear();
  mCp77LongToLatRear.clear();
  mCp77LatToLongFront.clear();
  mCp77LatToLongRear.clear();
  mBikeSteerInput = 0.0f;
  mBikeLeanIntegral = 0.0f;
  mBikeSpeedToTilt.clear();
  mBikeInputToTilt.clear();
  mBikeSpeedToTiltSpeed.clear();
}
void VehicleSystem::updateInputs(float throttle, float brake, float steer,
                                float handbrake, float dt)
{
  mCore.requireIdle("update_inputs");
  if (!mVehicle)
    throw std::runtime_error("no vehicle has been built");
  requireFinite(throttle, "throttle");
  requireFinite(brake, "brake");
  requireFinite(steer, "steer");
  requireFinite(handbrake, "handbrake");
  requireFinite(dt, "dt");
  if (dt <= 0.0f)
    throw py::value_error("dt must be positive");
  const float throttleInput = PxClamp(throttle, 0.0f, 1.0f);
  const float reverseInput = PxClamp(brake, 0.0f, 1.0f);
  mVehicleGearboxGasInput = throttleInput;
  mVehicleGearboxReverseInput = reverseInput;
  const float forwardSpeed = mVehicle->computeForwardSpeed();
  // Below this speed the vehicle counts as standing still; above it the
  // opposing input brakes instead of engaging the other direction.
  constexpr float standstillSpeed = 0.05f;
  float accelerator = 0.0f;
  float serviceBrake = 0.0f;
  if (reverseInput > 0.0f)
  {
    if (forwardSpeed >= standstillSpeed)
      serviceBrake = reverseInput;
    else
    {
      if (mDriveVehicle->mDriveDynData.getTargetGear() != PxVehicleGearsData::eREVERSE)
        mDriveVehicle->mDriveDynData.forceGearChange(PxVehicleGearsData::eREVERSE);
      accelerator = reverseInput;
    }
  }
  else if (throttleInput > 0.0f)
  {
    if (forwardSpeed <= -standstillSpeed)
      serviceBrake = throttleInput;
    else
    {
      if (mDriveVehicle->mDriveDynData.getTargetGear() == PxVehicleGearsData::eREVERSE)
        mDriveVehicle->mDriveDynData.forceGearChange(PxVehicleGearsData::eFIRST);
      accelerator = throttleInput;
    }
  }
  const float steerInput = PxClamp(steer, -1.0f, 1.0f);
  if (mVehicleKind == VehicleKind::Bike)
  {
    mBikeInputs.setAnalogAccel(accelerator);
    mBikeInputs.setAnalogBrake(serviceBrake);
    mBikeInputs.setAnalogSteer(steerInput);
    mBikeInputs.setAnalogHandbrake(PxClamp(handbrake, 0.0f, 1.0f));
    mBikeSteerInput = steerInput;
  }
  else
  {
    mVehicleInputs.setAnalogAccel(accelerator);
    mVehicleInputs.setAnalogBrake(serviceBrake);
    mVehicleInputs.setAnalogSteer(steerInput);
    mVehicleInputs.setAnalogHandbrake(PxClamp(handbrake, 0.0f, 1.0f));
  }
}
void VehicleSystem::configureCp77WheelSolver(
  const py::dict& params, const std::vector<PxVec3>& wheelCenters,
  const std::vector<float>& sprungMasses)
{
  const PxU32 wheelCount = static_cast<PxU32>(wheelCenters.size());
  if (wheelCount == 0 || sprungMasses.size() != wheelCount)
    throw py::value_error("Cp77 wheel solver geometry is inconsistent");

  auto wheelValues = [&](const char* key, float fallback) {
    py::str name(key);
    if (!params.contains(name))
      return std::vector<float>(wheelCount, fallback);
    auto values = params[name].cast<std::vector<float>>();
    requireExact(values, wheelCount, key);
    return values;
  };
  auto wheelValuesFallback = [&](const char* key, const std::vector<float>& fallback) {
    py::str name(key);
    if (!params.contains(name))
      return fallback;
    auto values = params[name].cast<std::vector<float>>();
    requireExact(values, wheelCount, key);
    return values;
  };

  std::vector<PxVec3> targetCenters = wheelCenters;
  if (params.contains("wheel_target_centers"))
  {
    const auto values = params["wheel_target_centers"].cast<std::vector<std::vector<float>>>();
    if (values.size() != wheelCount)
      throw py::value_error("wheel_target_centers must contain one XYZ vector per wheel");
    for (PxU32 i = 0; i < wheelCount; ++i)
      targetCenters[i] = decodeVec3(values[i], "wheel target center");
  }

  const auto radii = wheelValues("wheel_radii", 0.45f);
  const auto wheelMasses = wheelValues("wheel_masses", 20.0f);
  const auto compressions = wheelValues("suspension_compressions", 0.3f);
  const auto droops = wheelValues("suspension_droops", 0.1f);
  const auto visualLengths = wheelValuesFallback(
    "suspension_visual_lengths", compressions);
  const auto visualDroops = wheelValues("suspension_visual_droops", 0.1f);
  const auto verticalOffsets = wheelValues("wheel_vertical_offsets", 0.0f);
  const auto springStrengths = wheelValues("suspension_spring_strengths", 35000.0f);
  const auto genericDamping = wheelValues("suspension_damper_rates", 4500.0f);
  const auto compressionDamping = wheelValuesFallback(
    "suspension_compression_damper_rates", genericDamping);
  const auto reboundDamping = wheelValuesFallback(
    "suspension_rebound_damper_rates", genericDamping);
  const auto compressionDampingLow = wheelValues(
    "suspension_bound_damping_low_rates", 0.0f);
  const auto reboundDampingLow = wheelValues(
    "suspension_rebound_damping_low_rates", 0.0f);
  const auto lowRateCompression = wheelValues(
    "suspension_damping_low_rate_compressions", 0.0f);
  const auto highRateCompression = wheelValues(
    "suspension_damping_high_rate_compressions", 0.0f);
  const auto extremeScalars = wheelValues(
    "suspension_extreme_compression_scalars", 1.0f);
  const auto genericFriction = wheelValues("tire_frictions", 1.0f);
  const auto frictionCoefficients = wheelValuesFallback(
    "tire_friction_coefficients", genericFriction);
  const auto frictionLongitudinal = wheelValues(
    "tire_friction_longitudinal_multipliers", 1.0f);
  const auto frictionLateral = wheelValues(
    "tire_friction_lateral_multipliers", 1.0f);
  const auto rollingResistance = wheelValues(
    "tire_rolling_resistance_coefficients", 0.0f);
  const auto suspensionDirections = dictVec3Array(
    params, "suspension_directions", wheelCount, PxVec3(0.0f, 0.0f, -1.0f));
  const float antiSwaybarDampingScalar = dictFloat(
    params, "anti_swaybar_damping_scalar", mCp77AntiSwaybarDampingScalar);
  const float contactIncreaseTime = dictFloat(
    params, "smooth_wheel_contact_increase_time", mCp77ContactIncreaseTime);
  const float contactDecreaseTime = dictFloat(
    params, "smooth_wheel_contact_decrease_time", mCp77ContactDecreaseTime);
  const float turningRollFactor = dictFloat(
    params, "turning_roll_factor", mCp77TurningRollFactor);
  const float turningRollWeakContactMul = dictFloat(
    params, "turning_roll_factor_weak_contact_mul", mCp77TurningRollWeakContactMul);
  const float turningRollWeakContactThresholdMin = dictFloat(
    params, "turning_roll_factor_weak_contact_threshold_min", mCp77TurningRollWeakContactThresholdMin);
  const float turningRollWeakContactThresholdMax = dictFloat(
    params, "turning_roll_factor_weak_contact_threshold_max", mCp77TurningRollWeakContactThresholdMax);
  const float slipRatioMinSpeedThreshold = dictFloat(
    params, "slip_ratio_min_speed_threshold", mCp77SlipRatioMinSpeedThreshold);
  const float slipRatioCurveScale = dictFloat(
    params, "slip_ratio_curve_scale", mCp77SlipRatioCurveScale);
  const float slipAngleMinSpeedThreshold = dictFloat(
    params, "slip_angle_min_speed_threshold", mCp77SlipAngleMinSpeedThreshold);
  const float slipAngleCurveScale = dictFloat(
    params, "slip_angle_curve_scale", mCp77SlipAngleCurveScale);
  const float surfaceFrictionLongMultiplier = dictFloat(
    params, "surface_friction_long_multiplier", mCp77SurfaceFrictionLongMultiplier);
  const float surfaceFrictionLateralMultiplier = dictFloat(
    params, "surface_friction_lateral_multiplier", mCp77SurfaceFrictionLateralMultiplier);
  const float rollingResistanceFactor = dictFloat(
    params, "rolling_resistance_factor", mCp77RollingResistanceFactor);
  if (antiSwaybarDampingScalar < 0.0f || contactIncreaseTime < 0.0f ||
      contactDecreaseTime < 0.0f || turningRollFactor < 0.0f ||
      turningRollWeakContactMul < 0.0f || turningRollWeakContactThresholdMin < 0.0f ||
      turningRollWeakContactThresholdMax < 0.0f || slipRatioCurveScale < 0.0f ||
      slipAngleCurveScale < 0.0f || surfaceFrictionLongMultiplier < 0.0f ||
      surfaceFrictionLateralMultiplier < 0.0f || rollingResistanceFactor < 0.0f)
    throw py::value_error("Cp77 wheel solver drive-model parameters are invalid");

  auto updateDynamicCurve = [&](const char* key,
                                const std::vector<std::array<float, 2>>& current) {
    return params.contains(py::str(key)) ? dictDynamicCurve(params, key) : current;
  };
  const auto longTractionFront = updateDynamicCurve(
    "tire_long_traction_front", mCp77LongTractionFront);
  const auto longTractionRear = updateDynamicCurve(
    "tire_long_traction_rear", mCp77LongTractionRear);
  const auto latTractionFront = updateDynamicCurve(
    "tire_lat_traction_front", mCp77LatTractionFront);
  const auto latTractionRear = updateDynamicCurve(
    "tire_lat_traction_rear", mCp77LatTractionRear);
  const auto longToLatFront = updateDynamicCurve(
    "tire_long_to_lat_front", mCp77LongToLatFront);
  const auto longToLatRear = updateDynamicCurve(
    "tire_long_to_lat_rear", mCp77LongToLatRear);
  const auto latToLongFront = updateDynamicCurve(
    "tire_lat_to_long_front", mCp77LatToLongFront);
  const auto latToLongRear = updateDynamicCurve(
    "tire_lat_to_long_rear", mCp77LatToLongRear);

  if (longTractionFront.empty() || latTractionFront.empty())
    throw py::value_error(
      "Cp77 wheel solver requires resolved longitudinal and lateral traction curves");

  const std::vector<Cp77WheelState> previous = mCp77Wheels;
  std::vector<Cp77WheelState> nextWheels(wheelCount);
  for (PxU32 i = 0; i < wheelCount; ++i)
  {
    if (radii[i] <= 0.0f || wheelMasses[i] <= 0.0f ||
        compressions[i] < 0.0f || droops[i] < 0.0f ||
        compressions[i] + droops[i] <= 1.0e-6f ||
        visualLengths[i] <= 0.0f || visualDroops[i] < 0.0f ||
        springStrengths[i] <= 0.0f || compressionDamping[i] < 0.0f ||
        reboundDamping[i] < 0.0f || compressionDampingLow[i] < 0.0f ||
        reboundDampingLow[i] < 0.0f || lowRateCompression[i] < 0.0f ||
        highRateCompression[i] < 0.0f || extremeScalars[i] < 0.0f ||
        frictionCoefficients[i] < 0.0f || frictionLongitudinal[i] < 0.0f ||
        frictionLateral[i] < 0.0f || rollingResistance[i] < 0.0f ||
        sprungMasses[i] <= 0.0f)
      throw py::value_error("Cp77 wheel solver parameters are invalid");

    Cp77WheelState dynamic;
    bool geometryChanged = true;
    if (i < previous.size())
    {
      dynamic = previous[i];
      const Cp77WheelState& oldState = previous[i];
      geometryChanged =
        (oldState.centerLocal - targetCenters[i]).magnitudeSquared() > 1.0e-8f ||
        std::fabs(oldState.radius - radii[i]) > 1.0e-5f ||
        std::fabs(oldState.maxCompression - compressions[i]) > 1.0e-5f ||
        std::fabs(oldState.maxDroop - droops[i]) > 1.0e-5f ||
        std::fabs(oldState.verticalOffset - verticalOffsets[i]) > 1.0e-5f ||
        oldState.suspensionDirectionLocal.dot(suspensionDirections[i]) < 0.99999f;
    }
    Cp77WheelState& state = nextWheels[i];
    state = dynamic;
    state.centerLocal = targetCenters[i];
    state.suspensionDirectionLocal = suspensionDirections[i];
    state.radius = radii[i];
    state.wheelMass = wheelMasses[i];
    state.maxCompression = compressions[i];
    state.maxDroop = droops[i];
    state.visualSuspensionLength = visualLengths[i];
    state.visualSuspensionDroop = visualDroops[i];
    state.verticalOffset = verticalOffsets[i];
    state.springStrength = springStrengths[i];
    state.compressionDamper = compressionDamping[i];
    state.reboundDamper = reboundDamping[i];
    state.compressionDamperLow = compressionDampingLow[i];
    state.reboundDamperLow = reboundDampingLow[i];
    state.lowRateCompression = lowRateCompression[i];
    state.highRateCompression = highRateCompression[i];
    state.extremeCompressionScalar = extremeScalars[i];
    state.frictionCoefficient = frictionCoefficients[i];
    state.frictionLongitudinalMultiplier = frictionLongitudinal[i];
    state.frictionLateralMultiplier = frictionLateral[i];
    state.rollingResistanceCoefficient = rollingResistance[i];
    state.sprungMass = sprungMasses[i];
    if (geometryChanged)
    {
      state.previousCompression = 0.0f;
      state.compression = 0.0f;
      state.previousDampedForce = 0.0f;
      state.swayDisplacement = 0.0f;
      state.previousSwayDisplacement = 0.0f;
      state.previousCompressionValid = false;
      state.previousDampedForceValid = false;
      state.previousSwayDisplacementValid = false;
      state.extremeCompressionTimer = 0.0f;
      state.contactStrength = 0.0f;
      state.inContact = false;
    }
  }

  std::array<Cp77AxleState, 2> nextAxles{};
  if (wheelCount == 4)
  {
    auto axleValues = [&](const char* key) {
      py::str name(key);
      if (!params.contains(name))
        return std::vector<float>{0.0f, 0.0f};
      auto values = params[name].cast<std::vector<float>>();
      requireExact(values, 2, key);
      return values;
    };
    const auto stiffness = axleValues("anti_roll_stiffnesses");
    const auto limits = axleValues("anti_roll_displacement_limits");
    const auto lengths = axleValues("anti_roll_length_scalars");
    for (PxU32 axle = 0; axle < 2; ++axle)
    {
      if (stiffness[axle] < 0.0f || limits[axle] < 0.0f || lengths[axle] < 0.0f)
        throw py::value_error("Cp77 axle anti-roll parameters cannot be negative");
      nextAxles[axle].stiffness = stiffness[axle];
      nextAxles[axle].displacementLimit = limits[axle];
      nextAxles[axle].lengthScalar = lengths[axle];
    }
  }
  mCp77Wheels = std::move(nextWheels);
  mCp77Axles = nextAxles;
  mCp77AntiSwaybarDampingScalar = antiSwaybarDampingScalar;
  mCp77ContactIncreaseTime = contactIncreaseTime;
  mCp77ContactDecreaseTime = contactDecreaseTime;
  mCp77TurningRollFactor = turningRollFactor;
  mCp77TurningRollWeakContactMul = turningRollWeakContactMul;
  mCp77TurningRollWeakContactThresholdMin = turningRollWeakContactThresholdMin;
  mCp77TurningRollWeakContactThresholdMax = turningRollWeakContactThresholdMax;
  mCp77SlipRatioMinSpeedThreshold = slipRatioMinSpeedThreshold;
  mCp77SlipRatioCurveScale = slipRatioCurveScale;
  mCp77SlipAngleMinSpeedThreshold = slipAngleMinSpeedThreshold;
  mCp77SlipAngleCurveScale = slipAngleCurveScale;
  mCp77SurfaceFrictionLongMultiplier = surfaceFrictionLongMultiplier;
  mCp77SurfaceFrictionLateralMultiplier = surfaceFrictionLateralMultiplier;
  mCp77RollingResistanceFactor = rollingResistanceFactor;
  mCp77LongTractionFront = longTractionFront;
  mCp77LongTractionRear = longTractionRear.empty() ? longTractionFront : longTractionRear;
  mCp77LatTractionFront = latTractionFront;
  mCp77LatTractionRear = latTractionRear.empty() ? latTractionFront : latTractionRear;
  mCp77LongToLatFront = longToLatFront;
  mCp77LongToLatRear = longToLatRear.empty() ? longToLatFront : longToLatRear;
  mCp77LatToLongFront = latToLongFront;
  mCp77LatToLongRear = latToLongRear.empty() ? latToLongFront : latToLongRear;
}
PxVec3 VehicleSystem::cp77GroundNormal() const
{
  PxVec3 normal(0.0f);
  float totalWeight = 0.0f;
  for (const Cp77WheelState& wheel : mCp77Wheels)
  {
    if (!wheel.inContact || wheel.contactStrength <= 0.0f)
      continue;
    normal += wheel.contactNormal * wheel.contactStrength;
    totalWeight += wheel.contactStrength;
  }
  if (totalWeight <= 1.0e-5f || normal.normalize() <= 1.0e-5f)
    return PxVec3(0.0f, 0.0f, 1.0f);
  return normal;
}
void VehicleSystem::updateCp77WheelVisuals()
{
  if (!mVehicle || mCp77Wheels.size() != mVehicleWheelCount)
    return;
  PxRigidDynamic* actor = mVehicle->getRigidDynamicActor();
  const PxU32 shapeCount = actor->getNbShapes();
  std::vector<PxShape*> shapes(shapeCount);
  if (shapeCount)
    actor->getShapes(shapes.data(), shapeCount);
  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    const PxI32 shapeIndex = mVehicle->mWheelsSimData.getWheelShapeMapping(i);
    if (shapeIndex < 0 || static_cast<PxU32>(shapeIndex) >= shapeCount)
      continue;
    Cp77WheelState& wheel = mCp77Wheels[i];
    PxTransform localPose = shapes[shapeIndex]->getLocalPose();
    const float logicalWheelZ = wheel.centerLocal.z - wheel.verticalOffset -
      wheel.maxDroop + wheel.compression;
    const float directionZ = wheel.suspensionDirectionLocal.z;
    if (wheel.visualSuspensionLength > 1.0e-6f && directionZ < -1.0e-5f)
    {
      const PxVec3 suspensionOrigin = wheel.centerLocal -
        wheel.suspensionDirectionLocal * wheel.visualSuspensionLength;
      const float verticalRatio = PxMax(-directionZ, 1.0e-5f);
      const float relaxedVisualLength = wheel.visualSuspensionLength +
        wheel.visualSuspensionDroop + wheel.verticalOffset / verticalRatio;
      const float verticalDistance = PxMin(
        suspensionOrigin.z - logicalWheelZ, relaxedVisualLength);
      const float visualDisplacement = PxMin(
        verticalDistance / verticalRatio, relaxedVisualLength);
      localPose.p = suspensionOrigin +
        wheel.suspensionDirectionLocal * visualDisplacement;
    }
    else
    {
      localPose.p = wheel.centerLocal;
      localPose.p.z = logicalWheelZ;
    }
    shapes[shapeIndex]->setLocalPose(localPose);
  }
}
void VehicleSystem::solveCp77Wheels(float dt)
{
  if (!mCp77WheelSolverEnabled || !mVehicle || !mBatchQuery ||
      mCp77Wheels.size() != mVehicleWheelCount || dt <= 0.0f)
    return;

  PxRigidDynamic* actor = mVehicle->getRigidDynamicActor();
  const PxTransform actorPose = actor->getGlobalPose();
  const PxVec3 cmWorld = actorPose.transform(actor->getCMassLocalPose().p);
  const PxVec3 linearVelocity = actor->getLinearVelocity();
  const PxVec3 angularVelocity = actor->getAngularVelocity();
  const PxHitFlags hitFlags = PxHitFlag::ePOSITION | PxHitFlag::eNORMAL;
  PxQueryFilterData queryFilter;
  queryFilter.flags = PxQueryFlag::eSTATIC | PxQueryFlag::eDYNAMIC |
                      PxQueryFlag::ePREFILTER;

  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    Cp77WheelState& wheel = mCp77Wheels[i];
    const float springLength = wheel.maxCompression + wheel.maxDroop;
    PxVec3 originLocal = wheel.centerLocal;
    originLocal.z += wheel.maxCompression - wheel.verticalOffset;
    const PxVec3 originWorld = actorPose.transform(originLocal);
    PxVec3 directionWorld = actorPose.q.rotate(PxVec3(0.0f, 0.0f, -1.0f));
    if (directionWorld.normalize() <= 1.0e-5f)
      directionWorld = PxVec3(0.0f, 0.0f, -1.0f);
    mBatchQuery->raycast(
      originWorld, directionWorld, springLength + wheel.radius, 0,
      hitFlags, queryFilter);
  }
  mBatchQuery->execute();

  std::vector<float> swayForce(mVehicleWheelCount, 0.0f);
  bool extremeCompressionOccurring = false;
  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    Cp77WheelState& wheel = mCp77Wheels[i];
    const PxRaycastQueryResult& result = mRaycastResults[i];
    const PxRaycastHit* hit = result.hasBlock ? &result.block : nullptr;
    const bool hasHit = hit && hit->distance >= 0.0f;
    const float springLength = wheel.maxCompression + wheel.maxDroop;
    float compression = wheel.previousCompressionValid ? wheel.previousCompression : 0.0f;
    if (hasHit)
    {
      const float centerDistance = PxMax(hit->distance - wheel.radius, 0.0f);
      compression = PxClamp(springLength - centerDistance, 0.0f, springLength);
      wheel.contactPoint = hit->position;
      wheel.contactNormal = hit->normal;
      if (wheel.contactNormal.normalize() <= 1.0e-5f)
        wheel.contactNormal = PxVec3(0.0f, 0.0f, 1.0f);
    }

    wheel.extremeCompressionEvent = false;
    if (hasHit && wheel.reboundDamper > 0.0f &&
        wheel.previousCompressionValid && compression > wheel.previousCompression)
    {
      const float delta = compression - wheel.previousCompression;
      wheel.extremeCompressionEvent = wheel.previousCompression > 0.0f &&
        (delta > wheel.radius * 0.2f || wheel.extremeCompressionTimer > 0.0f);
      compression = PxMin(
        compression, wheel.previousCompression + wheel.radius * 0.5f);
    }
    if (wheel.extremeCompressionEvent)
    {
      wheel.extremeCompressionTimer = wheel.extremeCompressionTimer > 0.0f
        ? PxMax(wheel.extremeCompressionTimer - dt, 0.0f)
        : 0.07f;
      extremeCompressionOccurring = true;
    }
    else
    {
      wheel.extremeCompressionTimer = 0.0f;
    }
    wheel.suspensionVelocity = wheel.previousCompressionValid
      ? (wheel.previousCompression - compression) / PxMax(dt, 1.0e-5f)
      : 0.0f;
    wheel.compression = compression;
    wheel.inContact = hasHit;
    const float contactTarget = hasHit ? 1.0f : 0.0f;
    const float contactTime = hasHit
      ? mCp77ContactIncreaseTime
      : mCp77ContactDecreaseTime;
    if (contactTime <= 1.0e-5f)
    {
      wheel.contactStrength = contactTarget;
    }
    else
    {
      const float contactDelta = dt / contactTime;
      wheel.contactStrength = PxClamp(
        wheel.contactStrength + PxClamp(contactTarget - wheel.contactStrength,
          -contactDelta, contactDelta), 0.0f, 1.0f);
    }
    wheel.springForce = 0.0f;
    wheel.normalLoad = 0.0f;
    wheel.tireLoad = 0.0f;
    wheel.longitudinalSlip = 0.0f;
    wheel.lateralSlip = 0.0f;
    wheel.longitudinalForce = 0.0f;
    wheel.lateralForce = 0.0f;
    wheel.effectiveFriction = 0.0f;
  }

  for (Cp77WheelState& wheel : mCp77Wheels)
    wheel.swayDisplacement = 0.0f;

  if (mVehicleWheelCount == 4)
  {

    const std::array<std::array<PxU32, 2>, 2> axleWheels{{{{0, 1}}, {{2, 3}}}};
    for (PxU32 axle = 0; axle < 2; ++axle)
    {
      const Cp77AxleState& bar = mCp77Axles[axle];
      if (bar.stiffness <= 0.0f)
        continue;
      const PxU32 left = axleWheels[axle][0];
      const PxU32 right = axleWheels[axle][1];
      float displacement =
        mCp77Wheels[left].compression - mCp77Wheels[right].compression;
      if (bar.displacementLimit > 0.0f)
        displacement = PxClamp(
          displacement, -bar.displacementLimit, bar.displacementLimit);
      const float totalForce = displacement * bar.stiffness;
      mCp77Wheels[left].swayDisplacement = displacement * 0.5f;
      mCp77Wheels[right].swayDisplacement = -displacement * 0.5f;
      swayForce[left] += totalForce * 0.5f;
      swayForce[right] -= totalForce * 0.5f;

      if (bar.lengthScalar > 0.0f && std::fabs(totalForce) > 1.0e-4f)
      {
        const float trackWidth = std::fabs(
          mCp77Wheels[right].centerLocal.x - mCp77Wheels[left].centerLocal.x);
        const float lever = trackWidth * bar.lengthScalar * 0.5f;
        const float side = totalForce >= 0.0f ? -1.0f : 1.0f;
        PxVec3 torqueOriginLocal = mCp77Wheels[left].centerLocal;
        torqueOriginLocal.x = side * lever;
        const PxVec3 torqueOriginWorld = actorPose.transform(torqueOriginLocal);
        const PxVec3 actorUp = actorPose.q.rotate(PxVec3(0.0f, 0.0f, 1.0f));
        const PxVec3 torqueImpulse = actorUp * (std::fabs(totalForce) * dt);
        actor->addTorque(
          (torqueOriginWorld - cmWorld).cross(torqueImpulse),
          PxForceMode::eIMPULSE, true);
      }
    }
  }

  const PxU32 shapeCount = actor->getNbShapes();
  std::vector<PxShape*> shapes(shapeCount);
  if (shapeCount)
    actor->getShapes(shapes.data(), shapeCount);

  mVehicleInAir = true;
  const float chassisMass = PxMax(actor->getMass(), 1.0e-4f);
  const float vehicleSpeed = linearVelocity.magnitude();
  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    Cp77WheelState& wheel = mCp77Wheels[i];
    if (wheel.inContact)
      mVehicleInAir = false;
    if (!wheel.inContact && wheel.compression <= 0.001f)
    {
      wheel.compression = 0.0f;
      wheel.previousCompression = 0.0f;
      wheel.previousCompressionValid = true;
      wheel.previousDampedForce = 0.0f;
      wheel.previousDampedForceValid = false;
      wheel.previousSwayDisplacement = wheel.swayDisplacement;
      wheel.previousSwayDisplacementValid = true;
      continue;
    }

    PxVec3 directionWorld = actorPose.q.rotate(PxVec3(0.0f, 0.0f, -1.0f));
    if (directionWorld.normalize() <= 1.0e-5f)
      directionWorld = PxVec3(0.0f, 0.0f, -1.0f);

    const bool legacyDamping = wheel.reboundDamper < 0.001f;
    if (legacyDamping)
    {
      if (wheel.inContact)
      {
        const PxVec3 contactVelocity = linearVelocity +
          angularVelocity.cross(wheel.contactPoint - cmWorld);
        wheel.suspensionVelocity = contactVelocity.dot(-directionWorld);
      }
      else
      {
        wheel.suspensionVelocity = 0.0f;
      }
    }
    else
    {
      const PxU32 axleIndex = mVehicleWheelCount == 4 ? (i < 2 ? 0u : 1u) : 0u;
      const bool swaybarEnabled =
        mVehicleWheelCount == 4 && mCp77Axles[axleIndex].stiffness > 0.01f;
      if (swaybarEnabled && wheel.previousSwayDisplacementValid)
      {
        const float swayDelta =
          std::fabs(wheel.previousSwayDisplacement - wheel.swayDisplacement);
        const float swayDirection =
          wheel.previousSwayDisplacement < wheel.swayDisplacement
            ? -mCp77AntiSwaybarDampingScalar
            : mCp77AntiSwaybarDampingScalar;
        wheel.suspensionVelocity +=
          swayDelta * swayDirection / PxMax(dt, 1.0e-5f);
      }

      if (extremeCompressionOccurring && wheel.suspensionVelocity < -1.0f)
      {
        const float maximumDamperSpeed = -1.5f * vehicleSpeed;
        if (wheel.suspensionVelocity < maximumDamperSpeed)
          wheel.suspensionVelocity = maximumDamperSpeed;
      }
    }

    float damping = wheel.compressionDamper;
    if (!legacyDamping)
    {
      const float highDamping = wheel.suspensionVelocity > 0.0f
        ? wheel.reboundDamper : wheel.compressionDamper;
      const float lowDamping = wheel.suspensionVelocity > 0.0f
        ? wheel.reboundDamperLow : wheel.compressionDamperLow;
      damping = highDamping;
      if (wheel.compressionDamperLow > 0.0f &&
          wheel.highRateCompression > wheel.lowRateCompression)
      {
        const float alpha = PxClamp(
          (wheel.compression - wheel.lowRateCompression) /
          (wheel.highRateCompression - wheel.lowRateCompression), 0.0f, 1.0f);
        damping = lowDamping + (highDamping - lowDamping) * alpha;
      }
    }

    const float springLength = wheel.maxCompression + wheel.maxDroop;
    const float springOnly =
      wheel.springStrength * PxMin(wheel.compression, springLength);
    const float damperForce = damping * wheel.suspensionVelocity;
    float wheelGravityForce = 0.0f;
    if (wheel.suspensionVelocity > -0.05f)
    {
      PxVec3 gravityUp = -mCore.mGravity;
      const float gravityMagnitude = gravityUp.normalize();
      if (gravityMagnitude > 1.0e-5f)
      {
        const PxVec3 actorUp = actorPose.q.rotate(PxVec3(0.0f, 0.0f, 1.0f));
        const float upright = PxClamp(actorUp.dot(gravityUp), 0.0f, 1.0f);
        const float wheelGravity =
          std::asin(upright) / PxHalfPi * gravityMagnitude;
        const float gravityBlend = wheel.suspensionVelocity >= 0.0f
          ? 1.0f
          : PxClamp(1.0f - wheel.suspensionVelocity / -0.05f, 0.0f, 1.0f);
        const float contactSign = wheel.inContact ? 1.0f : -1.0f;
        wheelGravityForce = wheelGravity * wheel.wheelMass * gravityBlend * contactSign;
      }
    }

    float currentDampedForce =
      springOnly + swayForce[i] - wheelGravityForce - damperForce;
    if (wheel.suspensionVelocity <= 0.0f && wheel.extremeCompressionTimer > 0.0f)
      currentDampedForce *= wheel.extremeCompressionScalar;
    const float previousDampedForce = wheel.previousDampedForceValid
      ? wheel.previousDampedForce
      : 0.0f;
    wheel.previousDampedForce = currentDampedForce;
    wheel.previousDampedForceValid = true;

    if (!wheel.inContact)
    {
      const float springImpulse =
        0.5f * (previousDampedForce + currentDampedForce) * dt;
      wheel.compression = PxMax(
        wheel.compression - std::fabs(springImpulse) / chassisMass, 0.0f);
      if (wheel.compression <= 0.001f)
      {
        wheel.compression = 0.0f;
        wheel.previousDampedForce = 0.0f;
        wheel.previousDampedForceValid = false;
      }
      wheel.springForce = 0.0f;
      wheel.normalLoad = 0.0f;
      wheel.tireLoad = 0.0f;
      wheel.previousCompression = wheel.compression;
      wheel.previousCompressionValid = true;
      wheel.previousSwayDisplacement = wheel.swayDisplacement;
      wheel.previousSwayDisplacementValid = true;
      continue;
    }

    const float suspensionForce = 0.5f * (
      PxMax(previousDampedForce, 0.0f) + PxMax(currentDampedForce, 0.0f));
    wheel.springForce = suspensionForce;
    wheel.normalLoad = suspensionForce;
    wheel.previousCompression = wheel.compression;
    wheel.previousCompressionValid = true;
    wheel.previousSwayDisplacement = wheel.swayDisplacement;
    wheel.previousSwayDisplacementValid = true;

    const PxVec3 springImpulse = -directionWorld * (suspensionForce * dt);
    PxRigidBodyExt::addForceAtPos(
      *actor, springImpulse, wheel.contactPoint, PxForceMode::eIMPULSE, true);
  }

  // Every wheel's friction candidate is computed from the same post-suspension
  // body state, then the cached forces are applied sequentially. Keeping the
  // phases separate avoids wheel-order bias in the lateral response.
  struct PendingTireForce
  {
    bool active = false;
    PxVec3 groundForward = PxVec3(0.0f);
    PxVec3 groundRight = PxVec3(0.0f);
    float longitudinalForce = 0.0f;
    float lateralForce = 0.0f;
  };
  std::vector<PendingTireForce> pendingTireForces(mVehicleWheelCount);
  const PxVec3 frictionLinearVelocity = actor->getLinearVelocity();
  const PxVec3 frictionAngularVelocity = actor->getAngularVelocity();

  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    Cp77WheelState& wheel = mCp77Wheels[i];
    if (!wheel.inContact)
      continue;

    const PxI32 shapeIndex = mVehicle->mWheelsSimData.getWheelShapeMapping(i);
    PxVec3 wheelRight = actorPose.q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
    if (shapeIndex >= 0 && static_cast<PxU32>(shapeIndex) < shapeCount)
      wheelRight = actorPose.q.rotate(
        shapes[shapeIndex]->getLocalPose().q.rotate(PxVec3(1.0f, 0.0f, 0.0f)));
    wheelRight -= wheel.contactNormal * wheelRight.dot(wheel.contactNormal);
    if (wheelRight.normalize() <= 1.0e-5f)
      continue;
    PxVec3 groundForward = wheel.contactNormal.cross(wheelRight);
    if (groundForward.normalize() <= 1.0e-5f)
      continue;
    PxVec3 groundRight = groundForward.cross(wheel.contactNormal);
    if (groundRight.normalize() <= 1.0e-5f)
      continue;

    const PxVec3 pointVelocity = frictionLinearVelocity +
      frictionAngularVelocity.cross(wheel.contactPoint - cmWorld);
    const float groundLongSpeed = pointVelocity.dot(groundForward);
    const float groundLatSpeed = pointVelocity.dot(groundRight);
    const float wheelOmega = mVehicle->mWheelsDynData.getWheelRotationSpeed(i);
    const float rawLongSpeedDiff = wheelOmega * wheel.radius - groundLongSpeed;
    wheel.longitudinalSlip = rawLongSpeedDiff;
    wheel.lateralSlip = groundLatSpeed;

    const float gravityMagnitude = mCore.mGravity.magnitude();
    wheel.tireLoad = wheel.sprungMass * gravityMagnitude * wheel.contactStrength;

    auto cp77ScaledSlip = [](float speedDiff, float groundSpeed,
                               float threshold, float curveScale)
    {
      const float absGroundSpeed = std::fabs(groundSpeed);
      if (absGroundSpeed < threshold || threshold <= 0.0f)
      {
        return speedDiff * proportionalClamp(
          1.0f, curveScale, absGroundSpeed, 0.5f, threshold);
      }
      return curveScale * speedDiff *
        (threshold / PxMax(absGroundSpeed, 1.0e-5f));
    };

    const float totalGroundSpeed = pointVelocity.magnitude();
    wheel.longitudinalSlip = cp77ScaledSlip(
      wheel.longitudinalSlip, groundLongSpeed,
      mCp77SlipRatioMinSpeedThreshold, mCp77SlipRatioCurveScale);
    wheel.lateralSlip = cp77ScaledSlip(
      wheel.lateralSlip, totalGroundSpeed,
      mCp77SlipAngleMinSpeedThreshold, mCp77SlipAngleCurveScale);

    const bool rearWheel = mVehicleWheelCount == 4 ? i >= 2 : i >= 1;
    const auto& longCurve = rearWheel ? mCp77LongTractionRear : mCp77LongTractionFront;
    const auto& latCurve = rearWheel ? mCp77LatTractionRear : mCp77LatTractionFront;
    const auto& longToLatCurve = rearWheel ? mCp77LongToLatRear : mCp77LongToLatFront;
    const auto& latToLongCurve = rearWheel ? mCp77LatToLongRear : mCp77LatToLongFront;

    // Missing primary traction data must never become full-scale Coulomb friction.
    // Python normally rejects this configuration before native build; zero is the
    // fail-safe if a malformed payload reaches the bridge.
    float longCoeff = evaluateCurve(longCurve, std::fabs(wheel.longitudinalSlip), 0.0f) *
      wheel.frictionLongitudinalMultiplier * mCp77SurfaceFrictionLongMultiplier;
    float latCoeff = evaluateCurve(latCurve, std::fabs(wheel.lateralSlip), 0.0f) *
      wheel.frictionLateralMultiplier * mCp77SurfaceFrictionLateralMultiplier;
    latCoeff *= evaluateCurve(longToLatCurve, std::fabs(wheel.longitudinalSlip), 1.0f);
    longCoeff *= evaluateCurve(latToLongCurve, std::fabs(wheel.lateralSlip), 1.0f);
    longCoeff = PxMax(longCoeff, 0.0f);
    latCoeff = PxMax(latCoeff, 0.0f);
    wheel.effectiveFriction = std::sqrt(PxMax(longCoeff * latCoeff, 0.0f));

    const float longMagnitude = longCoeff * wheel.tireLoad;
    const float latMagnitude = latCoeff * wheel.tireLoad;
    const float longForce = wheel.longitudinalSlip == 0.0f
      ? 0.0f : (wheel.longitudinalSlip > 0.0f ? longMagnitude : -longMagnitude);
    const float latForce = wheel.lateralSlip == 0.0f
      ? 0.0f : (wheel.lateralSlip > 0.0f ? -latMagnitude : latMagnitude);

    PendingTireForce& pending = pendingTireForces[i];
    pending.active = true;
    pending.groundForward = groundForward;
    pending.groundRight = groundRight;
    pending.longitudinalForce = longForce;
    pending.lateralForce = latForce;
    wheel.longitudinalForce = longForce;
    wheel.lateralForce = latForce;

    const PxVehicleWheelData wheelData = mVehicle->mWheelsSimData.getWheelData(i);
    if (wheelData.mMOI > 1.0e-6f && wheel.radius > 1.0e-6f)
    {
      float frictionTorque = -longMagnitude * wheel.radius *
        (rawLongSpeedDiff > 0.0f ? 1.0f : (rawLongSpeedDiff < 0.0f ? -1.0f : 0.0f));
      const float maxFrictionTorque =
        (rawLongSpeedDiff / wheel.radius) / PxMax(dt, 1.0e-4f) * wheelData.mMOI;
      frictionTorque = frictionTorque >= 0.0f
        ? PxMin(frictionTorque, std::fabs(maxFrictionTorque))
        : -PxMin(std::fabs(frictionTorque), std::fabs(maxFrictionTorque));
      mVehicle->mWheelsDynData.setWheelRotationSpeed(
        i, wheelOmega + frictionTorque / wheelData.mMOI * dt);
    }
  }

  // Apply the cached candidates in wheel order. The body velocity is
  // recalculated after each wheel and used only for the low-speed lateral
  // no-overshoot clamp.
  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    PendingTireForce& pending = pendingTireForces[i];
    if (!pending.active)
      continue;
    Cp77WheelState& wheel = mCp77Wheels[i];
    float latForce = pending.lateralForce;

    if (std::fabs(latForce) > 1.0e-6f)
    {
      const PxVec3 lateralDirection =
        latForce > 0.0f ? pending.groundRight : -pending.groundRight;
      const PxVec3 arm = wheel.contactPoint - cmWorld;
      const PxVec3 angularImpulse = arm.cross(lateralDirection);
      const PxTransform cmPose = actorPose * actor->getCMassLocalPose();
      const PxVec3 angularImpulseMass = cmPose.q.rotateInv(angularImpulse);
      const PxVec3 invInertia = actor->getMassSpaceInvInertiaTensor();
      const PxVec3 deltaOmegaMass(
        angularImpulseMass.x * invInertia.x,
        angularImpulseMass.y * invInertia.y,
        angularImpulseMass.z * invInertia.z);
      const PxVec3 deltaOmegaWorld = cmPose.q.rotate(deltaOmegaMass);
      const PxVec3 deltaPointVelocity =
        lateralDirection * actor->getInvMass() + deltaOmegaWorld.cross(arm);
      const float unitImpulseResponse =
        deltaPointVelocity.dot(lateralDirection);
      if (unitImpulseResponse > 1.0e-8f)
      {
        const PxVec3 currentPointVelocity = actor->getLinearVelocity() +
          actor->getAngularVelocity().cross(arm);
        const float maxLateralImpulse =
          -currentPointVelocity.dot(lateralDirection) / unitImpulseResponse;
        if (maxLateralImpulse > 0.0f)
        {
          const float maxLateralForce =
            maxLateralImpulse / PxMax(dt, 1.0e-4f);
          const float clampedMagnitude =
            PxMin(std::fabs(latForce), maxLateralForce);
          latForce = latForce >= 0.0f ? clampedMagnitude : -clampedMagnitude;
        }
      }
    }

    wheel.lateralForce = latForce;
    const PxVec3 tireImpulse =
      (pending.groundForward * pending.longitudinalForce +
       pending.groundRight * latForce) * dt;
    actor->addForce(tireImpulse, PxForceMode::eIMPULSE, true);
    PxVec3 tireTorqueImpulse =
      (wheel.contactPoint - cmWorld).cross(tireImpulse);
    PxVec3 localTireTorque = actorPose.q.rotateInv(tireTorqueImpulse);
    float avgContactStrength = 0.0f;
    for (const Cp77WheelState& cp77Wheel : mCp77Wheels)
      avgContactStrength += cp77Wheel.contactStrength;
    avgContactStrength /= PxMax(static_cast<float>(mVehicleWheelCount), 1.0f);
    const float weakContactMul = proportionalClamp(
      mCp77TurningRollWeakContactMul, 1.0f, avgContactStrength,
      mCp77TurningRollWeakContactThresholdMax,
      mCp77TurningRollWeakContactThresholdMin);
    const float rollReductionFactor = mCp77TurningRollFactor * weakContactMul;
    const float pitchReductionFactor = 1.0f;
    localTireTorque.x *= pitchReductionFactor;
    localTireTorque.y *= rollReductionFactor;
    tireTorqueImpulse = actorPose.q.rotate(localTireTorque);
    actor->addTorque(tireTorqueImpulse, PxForceMode::eIMPULSE, true);
  }

  // Rolling resistance is applied after wheel friction, as a separate body
  // impulse rather than folded into the tire traction ellipse.
  for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
  {
    const PendingTireForce& pending = pendingTireForces[i];
    Cp77WheelState& wheel = mCp77Wheels[i];
    if (!pending.active || wheel.tireLoad <= 0.0f)
      continue;
    const float forwardSpeed = actor->getLinearVelocity().dot(pending.groundForward);
    if (std::fabs(forwardSpeed) <= 1.0e-6f)
      continue;
    const float speedKmh = std::fabs(forwardSpeed) * 3.6f;
    const float rollingCoeff = 0.005f + 0.33f *
      (0.01f + mCp77RollingResistanceFactor * speedKmh / 10000.0f);
    float rollingForce = rollingCoeff * wheel.tireLoad *
      (forwardSpeed > 0.0f ? 1.0f : -1.0f);
    const float perWheelMomentum = actor->getMass() * forwardSpeed /
      PxMax(static_cast<float>(mVehicleWheelCount), 1.0f);
    rollingForce = rollingForce >= 0.0f
      ? PxMin(rollingForce, std::fabs(perWheelMomentum))
      : -PxMin(std::fabs(rollingForce), std::fabs(perWheelMomentum));
    const PxVec3 rollingImpulse = -pending.groundForward * (rollingForce * dt);
    actor->addForce(rollingImpulse, PxForceMode::eIMPULSE, true);
    PxVec3 rollingTorque = (wheel.contactPoint - cmWorld).cross(rollingImpulse);
    PxVec3 localRollingTorque = actorPose.q.rotateInv(rollingTorque);
    localRollingTorque.y *= mCp77TurningRollFactor;
    rollingTorque = actorPose.q.rotate(localRollingTorque);
    actor->addTorque(rollingTorque, PxForceMode::eIMPULSE, true);
  }

  updateCp77WheelVisuals();
}
void VehicleSystem::updateBikeBalance(float dt)
{
  if (!mVehicleNW)
    return;
  if (mVehicleInAir)
  {
    mBikeLeanIntegral = 0.0f;
    return;
  }
  PxRigidDynamic* actor = mVehicleNW->getRigidDynamicActor();
  const PxTransform pose = actor->getGlobalPose();
  const PxVec3 groundUp = cp77GroundNormal();
  PxVec3 forward = pose.q.rotate(PxVec3(0.0f, 1.0f, 0.0f));
  forward -= groundUp * forward.dot(groundUp);
  if (forward.normalize() < 1.0e-4f)
    return;
  const PxVec3 right = forward.cross(groundUp).getNormalized();
  const PxVec3 bikeUp = pose.q.rotate(PxVec3(0.0f, 0.0f, 1.0f));
  const float roll = std::atan2(bikeUp.dot(right), bikeUp.dot(groundUp));
  const float forwardSpeed = mVehicleNW->computeForwardSpeed();
  const float speed = std::fabs(forwardSpeed);
  const float speedFactor = PxClamp(
    evaluateCurve(mBikeSpeedToTilt, forwardSpeed, 0.0f), -1.0f, 1.0f);
  const float inputFactor = PxClamp(
    evaluateCurve(mBikeInputToTilt, std::fabs(mBikeSteerInput), 0.0f),
    0.0f, 1.0f);
  const float steerSign = mBikeSteerInput < 0.0f ? -1.0f :
    (mBikeSteerInput > 0.0f ? 1.0f : 0.0f);
  const float targetRoll = -steerSign * mBikeMaxLean *
    speedFactor * inputFactor;
  const float error = targetRoll - roll;
  mBikeLeanIntegral = PxClamp(
    mBikeLeanIntegral + error * dt, -mBikeMaxLean, mBikeMaxLean);
  const float rollRate = actor->getAngularVelocity().dot(forward);
  const float speedRateFactor = PxMax(
    evaluateCurve(mBikeSpeedToTiltSpeed, speed, 1.0f), 0.0f);
  const float rateLimit =
    (std::fabs(targetRoll) < std::fabs(roll) ? mBikeTiltReturnSpeed : mBikeTiltSpeed) *
    speedRateFactor;
  const float targetRollRate = PxClamp(
    mBikeLeanP * error + mBikeLeanI * mBikeLeanIntegral - mBikeLeanD * rollRate,
    -rateLimit, rateLimit);
  const float acceleration = (targetRollRate - rollRate) / PxMax(dt, 1.0e-4f);
  actor->addTorque(forward * acceleration, PxForceMode::eACCELERATION, true);
}
namespace
{
// Where a PhysX gear sits in the Cyberpunk gear ranges, which list reverse first, then the forward gears
size_t gameGearIndex(PxU32 gear)
{
  return gear == PxVehicleGearsData::eREVERSE
    ? 0u : 1u + static_cast<size_t>(gear - PxVehicleGearsData::eFIRST);
}
} // namespace

// The forward gear whose range holds the drive speed, stepping down or up from startingGear
PxU32 VehicleSystem::gameGearFromSpeed(PxU32 startingGear, float speed) const
{
  const PxU32 first = PxVehicleGearsData::eFIRST;
  const PxU32 top = first + static_cast<PxU32>(mVehicleGearMaxSpeeds.size()) - 2u;
  auto needsDownshift = [&](PxU32 gear)
  {
    return gear > first && mVehicleGearMinSpeeds[gameGearIndex(gear)] > speed;
  };
  auto needsUpshift = [&](PxU32 gear)
  {
    return gear < first ||
      (gear < top && speed > mVehicleGearMaxSpeeds[gameGearIndex(gear)]);
  };
  if (startingGear >= first && !needsDownshift(startingGear) && !needsUpshift(startingGear))
    return startingGear;
  PxU32 gear = PxMax(startingGear, first);
  if (needsDownshift(gear))
  {
    while (needsDownshift(gear))
      --gear;
    return gear;
  }
  while (needsUpshift(gear))
    ++gear;
  return gear;
}

// Whether the drive speed has reached the gear's range end, with drive wheels grounded and, in first, no wheelspin
bool VehicleSystem::gameGearHasTractionToShiftUp(PxU32 gear, float speed) const
{
  constexpr float shiftUpSpeedThreshold = 0.5f;
  constexpr float maxFirstGearLongitudinalSlip = 0.7f;
  if (speed + shiftUpSpeedThreshold <= mVehicleGearMaxSpeeds[gameGearIndex(gear)])
    return false;
  if (!mCp77WheelSolverEnabled || mCp77Wheels.size() != mVehicleWheelCount)
    return true;
  float contact = 0.0f;
  float slip = 0.0f;
  PxU32 count = 0;
  for (PxU32 wheelIndex : mVehicleDrivenWheelIndices)
  {
    if (wheelIndex >= mCp77Wheels.size())
      continue;
    contact += mCp77Wheels[wheelIndex].contactStrength;
    slip += mCp77Wheels[wheelIndex].longitudinalSlip;
    ++count;
  }
  if (count == 0)
    return true;
  contact /= static_cast<float>(count);
  slip /= static_cast<float>(count);
  if (contact <= 0.5f)
    return false;
  return gear != PxVehicleGearsData::eFIRST || slip <= maxFirstGearLongitudinalSlip;
}

// The automatic gearbox for forward driving over the Cyberpunk gear ranges
void VehicleSystem::updateGameGearbox(float dt)
{
  if (!mVehicleGameGearbox || !mDriveVehicle || mVehicleGearMaxSpeeds.size() < 2 ||
      mVehicleGearMaxEngineRpms.size() != mVehicleGearMaxSpeeds.size())
    return;
  PxVehicleDriveDynData& drive = mDriveVehicle->mDriveDynData;
  const PxU32 current = drive.getCurrentGear();
  if (drive.getTargetGear() != current)
  {
    mVehicleGearChangePending = true;
    return;
  }
  if (mVehicleGearChangePending)
  {
    mVehicleGearChangePending = false;
    mVehicleGearCooldownRemaining = mVehicleGearChangeCooldown;
  }
  if (mVehicleGearCooldownRemaining > 0.0f)
  {
    mVehicleGearCooldownRemaining = PxMax(mVehicleGearCooldownRemaining - dt, 0.0f);
    return;
  }
  const PxU32 first = PxVehicleGearsData::eFIRST;
  if (current < first)
    return;
  const float speed = mVehicle->computeForwardSpeed();
  if (speed < -0.5f)
    return;
  const PxU32 top = first + static_cast<PxU32>(mVehicleGearMaxSpeeds.size()) - 2u;
  const size_t index = gameGearIndex(current);
  const float engineRpm =
    drive.getEngineRotationSpeed() * 60.0f / (2.0f * PxPi);
  PxU32 target = current;
  if (mVehicleGearboxGasInput > 0.0f)
  {
    if (current < top && engineRpm >= mVehicleGearMaxEngineRpms[index])
    {
      if (gameGearHasTractionToShiftUp(current, speed))
        target = current + 1u;
    }
    else if (current != first && engineRpm < mVehicleGearMinEngineRpms[index])
    {
      target = gameGearFromSpeed(current, speed);
    }
  }
  else if (mVehicleGearboxReverseInput <= 0.0f && current > first)
  {
    // Coasting steps down once the engine falls to its idle speed, the lowest
    // engine speed of the first gear's range.
    const float idleRpm = mVehicleGearMinEngineRpms[gameGearIndex(first)];
    if (engineRpm <= idleRpm)
    {
      const PxU32 best = gameGearFromSpeed(current, speed);
      if (best < current)
        target = best;
    }
  }
  if (target != current)
  {
    drive.startGearChange(target);
    mVehicleGearChangePending = true;
  }
}

void VehicleSystem::updateAdaptiveGearRatio()
{
  if (!mVehicle || !mDriveVehicle || mVehicleGearMinSpeeds.empty() ||
      mVehicleGearMaxSpeeds.empty() || mVehicleGearMinEngineRpms.empty() ||
      mVehicleGearMaxEngineRpms.empty() || mVehicleDrivenWheelIndices.empty() ||
      mVehicleDriveWheelRadius <= 1.0e-6f)
    return;

  const PxU32 currentGear = mDriveVehicle->mDriveDynData.getCurrentGear();
  size_t mapIndex = mVehicleGearMinSpeeds.size();
  bool reverse = false;
  if (currentGear == PxVehicleGearsData::eREVERSE)
  {
    mapIndex = 0;
    reverse = true;
  }
  else if (currentGear >= PxVehicleGearsData::eFIRST)
  {
    mapIndex = 1u + static_cast<size_t>(currentGear - PxVehicleGearsData::eFIRST);
  }
  if (mapIndex >= mVehicleGearMinSpeeds.size())
    return;

  float wheelOmega = 0.0f;
  PxU32 sampleCount = 0;
  for (PxU32 wheelIndex : mVehicleDrivenWheelIndices)
  {
    if (wheelIndex >= mVehicleWheelCount)
      continue;
    wheelOmega += std::fabs(mVehicle->mWheelsDynData.getWheelRotationSpeed(wheelIndex));
    ++sampleCount;
  }
  if (sampleCount == 0)
    return;
  wheelOmega /= static_cast<float>(sampleCount);

  const float minSpeed = mVehicleGearMinSpeeds[mapIndex];
  const float maxSpeed = mVehicleGearMaxSpeeds[mapIndex];
  const float minEngineRpm = mVehicleGearMinEngineRpms[mapIndex];
  const float maxEngineRpm = mVehicleGearMaxEngineRpms[mapIndex];
  const float minAxleRpm = minSpeed / mVehicleDriveWheelRadius * 60.0f / (2.0f * PxPi);
  const float maxAxleRpm = maxSpeed / mVehicleDriveWheelRadius * 60.0f / (2.0f * PxPi);
  const float axleSpan = maxAxleRpm - minAxleRpm;
  if (axleSpan <= 1.0e-6f)
    return;

  const float slope = (maxEngineRpm - minEngineRpm) / axleSpan;
  const float base = maxEngineRpm - maxAxleRpm * slope;
  const float axleRpm = wheelOmega * 60.0f / (2.0f * PxPi);
  const float sampleAxleRpm = PxMax(axleRpm, PxMax(minAxleRpm, 1.0f));
  const float targetEngineRpm = PxMax(base + slope * sampleAxleRpm, 1.0f);
  const float adaptiveRatio = targetEngineRpm / sampleAxleRpm;
  if (!std::isfinite(adaptiveRatio) || adaptiveRatio <= 1.0e-6f)
    return;

  PxVehicleGearsData gears = mVehicle4W
    ? mVehicle4W->mDriveSimData.getGearsData()
    : mVehicleNW->mDriveSimData.getGearsData();
  gears.mRatios[currentGear] = reverse ? -adaptiveRatio : adaptiveRatio;
  if (mVehicle4W)
    mVehicle4W->mDriveSimData.setGearsData(gears);
  else
    mVehicleNW->mDriveSimData.setGearsData(gears);
}
void VehicleSystem::updateVehicleBeforeSimulation(float dt)
{
  if (!mVehicle)
    return;
  if (!mFrictionPairs || mVehicleFrictionGeneration != mCore.mMaterialGeneration)
    rebuildVehicleFrictionPairs();
  updateGameGearbox(dt);
  updateAdaptiveGearRatio();
  float torqueMultiplier = 1.0f;
  const PxU32 currentGear = mDriveVehicle->mDriveDynData.getCurrentGear();
  if (!mVehicleGearTorqueMultipliers.empty())
  {
    size_t multiplierIndex = mVehicleGearTorqueMultipliers.size();
    if (currentGear == PxVehicleGearsData::eREVERSE)
      multiplierIndex = 0;
    else if (currentGear >= PxVehicleGearsData::eFIRST)
      multiplierIndex = 1 + currentGear - PxVehicleGearsData::eFIRST;
    if (multiplierIndex < mVehicleGearTorqueMultipliers.size())
      torqueMultiplier = mVehicleGearTorqueMultipliers[multiplierIndex];
  }
  if (torqueMultiplier != mVehicleAppliedTorqueMultiplier)
  {
    PxVehicleEngineData engine = mVehicle4W
      ? mVehicle4W->mDriveSimData.getEngineData()
      : mVehicleNW->mDriveSimData.getEngineData();
    engine.mPeakTorque = mVehicleBasePeakTorque * torqueMultiplier;
    if (mVehicle4W)
      mVehicle4W->mDriveSimData.setEngineData(engine);
    else
      mVehicleNW->mDriveSimData.setEngineData(engine);
    mVehicleAppliedTorqueMultiplier = torqueMultiplier;
  }
  const PxVehiclePadSmoothingData smoothing = vehicleSmoothing(
    mVehicleSteerRiseRate, mVehicleSteerFallRate);
  const PxFixedSizeLookupTable<8> steerTable = vehicleSteerTable(
    mVehicleSteerValues, mVehicleSteerPairCount);
  if (mVehicleNW)
    PxVehicleDriveNWSmoothAnalogRawInputsAndSetAnalogInputs(
      smoothing, steerTable, mBikeInputs, dt, mVehicleInAir, *mVehicleNW);
  else
    PxVehicleDrive4WSmoothAnalogRawInputsAndSetAnalogInputs(
      smoothing, steerTable, mVehicleInputs, dt, mVehicleInAir, *mVehicle4W);
  PxVehicleWheels* vehicles[1] = {mVehicle};
  PxVehicleSuspensionRaycasts(
    mBatchQuery, 1, vehicles, static_cast<PxU32>(mRaycastResults.size()),
    mRaycastResults.data());
  PxRigidDynamic* vehicleActor = mVehicle->getRigidDynamicActor();
  const PxVec3 preSdkLinearVelocity = vehicleActor->getLinearVelocity();
  const PxVec3 preSdkAngularVelocity = vehicleActor->getAngularVelocity();
  PxVehicleUpdates(dt, mCore.mGravity, *mFrictionPairs, 1, vehicles,
                   &mVehicleWheelQueryResult);
  if (mCp77WheelSolverEnabled)
  {
    const PxVec3 sdkLinearVelocity = vehicleActor->getLinearVelocity();
    const PxVec3 sdkAngularVelocity = vehicleActor->getAngularVelocity();
    mVehicleSdkLinearVelocityDelta = sdkLinearVelocity - preSdkLinearVelocity;
    mVehicleSdkAngularVelocityDelta = sdkAngularVelocity - preSdkAngularVelocity;
    vehicleActor->setLinearVelocity(preSdkLinearVelocity, false);
    vehicleActor->setAngularVelocity(preSdkAngularVelocity, false);
  }
  else
  {
    mVehicleSdkLinearVelocityDelta = PxVec3(0.0f);
    mVehicleSdkAngularVelocityDelta = PxVec3(0.0f);
  }
  solveCp77Wheels(dt);
  updateBikeBalance(dt);
}
void VehicleSystem::updateVehicleAfterSimulation()
{
  if (!mVehicle)
    return;
  if (mCp77WheelSolverEnabled && mCp77Wheels.size() == mVehicleWheelCount)
    return;
  mVehicleInAir = true;
  for (const PxWheelQueryResult& result : mWheelQueryResults)
  {
    if (!result.isInAir)
    {
      mVehicleInAir = false;
      break;
    }
  }
}

void VehicleSystem::appendStats(py::dict& stats)
{
  stats["vehicle"] = mVehicle != nullptr;
  if (mVehicle)
  {
    PxRigidDynamic* actor = mVehicle->getRigidDynamicActor();
    const PxTransform pose = actor->getGlobalPose();
    const PxVec3 linear = actor->getLinearVelocity();
    const PxVec3 angular = actor->getAngularVelocity();
    stats["vehicle_handle"] = mVehicleActorHandle;
    stats["vehicle_kind"] =
      mVehicleKind == VehicleKind::Bike ? "BIKE" : "CAR";
    stats["wheel_count"] = mVehicleWheelCount;
    stats["vehicle_in_air"] = mVehicleInAir;
    stats["forward_speed"] = mVehicle->computeForwardSpeed();
    stats["sideways_speed"] = mVehicle->computeSidewaysSpeed();
    stats["current_gear"] = mDriveVehicle->mDriveDynData.getCurrentGear();
    stats["target_gear"] = mDriveVehicle->mDriveDynData.getTargetGear();
    stats["engine_omega"] = mDriveVehicle->mDriveDynData.getEngineRotationSpeed();
    stats["pose"] = std::vector<float>{pose.p.x, pose.p.y, pose.p.z,
                                        pose.q.x, pose.q.y, pose.q.z, pose.q.w};
    stats["linear_velocity"] =
      std::vector<float>{linear.x, linear.y, linear.z};
    stats["angular_velocity"] =
      std::vector<float>{angular.x, angular.y, angular.z};
    const PxTransform massPose = actor->getCMassLocalPose();
    const PxVec3 inertia = actor->getMassSpaceInertiaTensor();
    stats["chassis_mass"] = actor->getMass();
    stats["chassis_inertia"] = std::vector<float>{inertia.x, inertia.y, inertia.z};
    stats["chassis_mass_pose"] = std::vector<float>{
      massPose.p.x, massPose.p.y, massPose.p.z,
      massPose.q.x, massPose.q.y, massPose.q.z, massPose.q.w};
    stats["vehicle_sdk_linear_velocity_delta"] = std::vector<float>{
      mVehicleSdkLinearVelocityDelta.x,
      mVehicleSdkLinearVelocityDelta.y,
      mVehicleSdkLinearVelocityDelta.z};
    stats["vehicle_sdk_angular_velocity_delta"] = std::vector<float>{
      mVehicleSdkAngularVelocityDelta.x,
      mVehicleSdkAngularVelocityDelta.y,
      mVehicleSdkAngularVelocityDelta.z};
    py::list wheelPoses;
    const PxU32 shapeCount = actor->getNbShapes();
    if (shapeCount >= mVehicleWheelCount)
    {
      std::vector<PxShape*> shapes(shapeCount);
      actor->getShapes(shapes.data(), shapeCount);
      for (PxU32 i = 0; i < mVehicleWheelCount; ++i)
      {
        const PxTransform wheelPose = shapes[i]->getLocalPose();
        wheelPoses.append(std::vector<float>{
          wheelPose.p.x, wheelPose.p.y, wheelPose.p.z,
          wheelPose.q.x, wheelPose.q.y, wheelPose.q.z, wheelPose.q.w});
      }
    }
    stats["wheel_poses"] = wheelPoses;
    py::list wheelInAir;
    if (mCp77WheelSolverEnabled && mCp77Wheels.size() == mVehicleWheelCount)
    {
      for (const Cp77WheelState& wheel : mCp77Wheels)
        wheelInAir.append(!wheel.inContact);
    }
    else
    {
      for (const PxWheelQueryResult& result : mWheelQueryResults)
        wheelInAir.append(result.isInAir);
    }
    stats["wheel_in_air"] = wheelInAir;

    py::list contactStrengths;
    py::list compressions;
    py::list suspensionVelocities;
    py::list springForces;
    py::list normalLoads;
    py::list tireLoads;
    py::list longitudinalSlips;
    py::list lateralSlips;
    py::list longitudinalForces;
    py::list lateralForces;
    py::list effectiveFrictions;
    py::list contactPoints;
    py::list contactNormals;
    for (const Cp77WheelState& wheel : mCp77Wheels)
    {
      contactStrengths.append(wheel.contactStrength);
      compressions.append(wheel.compression);
      suspensionVelocities.append(wheel.suspensionVelocity);
      springForces.append(wheel.springForce);
      normalLoads.append(wheel.normalLoad);
      tireLoads.append(wheel.tireLoad);
      longitudinalSlips.append(wheel.longitudinalSlip);
      lateralSlips.append(wheel.lateralSlip);
      longitudinalForces.append(wheel.longitudinalForce);
      lateralForces.append(wheel.lateralForce);
      effectiveFrictions.append(wheel.effectiveFriction);
      contactPoints.append(std::vector<float>{
        wheel.contactPoint.x, wheel.contactPoint.y, wheel.contactPoint.z});
      contactNormals.append(std::vector<float>{
        wheel.contactNormal.x, wheel.contactNormal.y, wheel.contactNormal.z});
    }
    stats["wheel_contact_strengths"] = contactStrengths;
    stats["wheel_compressions"] = compressions;
    stats["wheel_suspension_velocities"] = suspensionVelocities;
    stats["wheel_spring_forces"] = springForces;
    stats["wheel_normal_loads"] = normalLoads;
    stats["wheel_tire_loads"] = tireLoads;
    stats["wheel_longitudinal_slips"] = longitudinalSlips;
    stats["wheel_lateral_slips"] = lateralSlips;
    stats["wheel_longitudinal_forces"] = longitudinalForces;
    stats["wheel_lateral_forces"] = lateralForces;
    stats["wheel_effective_frictions"] = effectiveFrictions;
    stats["wheel_contact_points"] = contactPoints;
    stats["wheel_contact_normals"] = contactNormals;
    if (mVehicleKind == VehicleKind::Bike)
    {
      const PxTransform bikePose = actor->getGlobalPose();
      const PxVec3 groundUp = cp77GroundNormal();
      PxVec3 forward = bikePose.q.rotate(PxVec3(0.0f, 1.0f, 0.0f));
      forward -= groundUp * forward.dot(groundUp);
      float lean = 0.0f;
      if (forward.normalize() >= 1.0e-4f)
      {
        const PxVec3 right = forward.cross(groundUp).getNormalized();
        const PxVec3 up = bikePose.q.rotate(PxVec3(0.0f, 0.0f, 1.0f));
        lean = std::atan2(up.dot(right), up.dot(groundUp));
      }
      stats["bike_lean"] = lean;
      const float forwardSpeed = mVehicle->computeForwardSpeed();
      const float speedFactor = PxClamp(
        evaluateCurve(mBikeSpeedToTilt, forwardSpeed, 0.0f), -1.0f, 1.0f);
      const float inputFactor = PxClamp(
        evaluateCurve(mBikeInputToTilt, std::fabs(mBikeSteerInput), 0.0f),
        0.0f, 1.0f);
      const float steerSign = mBikeSteerInput < 0.0f ? -1.0f :
        (mBikeSteerInput > 0.0f ? 1.0f : 0.0f);
      stats["bike_target_lean"] = -steerSign * mBikeMaxLean *
        speedFactor * inputFactor;
    }
  }
}

void registerVehicleBindings(py::module_& m)
{
  m.def("build_vehicle", [](py::dict params)
  {
    return getManager().vehicles().buildVehicle(std::move(params));
  });
  m.def("update_inputs", [](float throttle, float brake, float steer,
                             float handbrake, float dt)
  {
    getManager().vehicles().updateInputs(throttle, brake, steer, handbrake, dt);
  });
  m.def("update_vehicle_dynamics", [](py::dict params)
  {
    getManager().vehicles().updateVehicleDynamics(std::move(params));
  });
  m.def("get_vehicle_dynamic_state", []()
  {
    return getManager().vehicles().dynamicState();
  });
}
