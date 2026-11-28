#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include <pybind11/pybind11.h>

#include "PxPhysicsAPI.h"
#include "vehicle/PxVehicleDrive4W.h"
#include "vehicle/PxVehicleDriveNW.h"
#include "vehicle/PxVehicleSDK.h"
#include "vehicle/PxVehicleTireFriction.h"
#include "vehicle/PxVehicleUpdate.h"
#include "vehicle/PxVehicleUtilControl.h"
#include "vehicle/PxVehicleUtilSetup.h"

using namespace physx;
namespace py = pybind11;

class PhysXManager;
struct VehiclePowertrain;

class VehicleSystem
{
public:
    explicit VehicleSystem(PhysXManager& core) : mCore(core) {}
    VehicleSystem(const VehicleSystem&) = delete;
    VehicleSystem& operator=(const VehicleSystem&) = delete;

    void cleanupVehicle();
    void updateVehicleBeforeSimulation(float dt);
    void updateVehicleAfterSimulation();
    void resetFrictionGeneration() { mVehicleFrictionGeneration = 0; }
    bool isChassis(uint64_t handle) const { return handle == mVehicleActorHandle; }
    void appendStats(py::dict& stats);

    auto buildVehicle(py::dict params) -> uint64_t;
    void updateVehicleDynamics(py::dict params);
    // The motion a rebuilt vehicle continues from, which build_vehicle takes as dynamic_state
    py::dict dynamicState() const;
    void updateInputs(float throttle, float brake, float steer,
                      float handbrake, float dt);

private:
    enum class VehicleKind : uint8_t
    {
        None,
        Car,
        Bike,
    };

    PxVehicleWheels* mVehicle = nullptr;
    PxVehicleDrive* mDriveVehicle = nullptr;
    PxVehicleDrive4W* mVehicle4W = nullptr;
    PxVehicleDriveNW* mVehicleNW = nullptr;
    VehicleKind mVehicleKind = VehicleKind::None;
    PxU32 mVehicleWheelCount = 0;
    PxBatchQuery* mBatchQuery = nullptr;
    PxVehicleDrivableSurfaceToTireFrictionPairs* mFrictionPairs = nullptr;
    std::vector<PxRaycastQueryResult> mRaycastResults;
    std::vector<PxRaycastHit> mRaycastHits;
    std::vector<PxWheelQueryResult> mWheelQueryResults;
    PxVehicleWheelQueryResult mVehicleWheelQueryResult{};
    PxVehicleDrive4WRawInputData mVehicleInputs;
    PxVehicleDriveNWRawInputData mBikeInputs;
    uint64_t mVehicleActorHandle = 0;
    std::array<float, 2> mVehicleTireFrictions{{1.0f, 1.0f}};
    std::array<PxF32, 16> mVehicleSteerValues{{
      0.0f, 0.75f, 5.0f, 0.75f, 30.0f, 0.125f, 120.0f, 0.1f}};
    PxU32 mVehicleSteerPairCount = 4;
    float mVehicleSteerRiseRate = 2.5f;
    float mVehicleSteerFallRate = 5.0f;
    float mVehicleBasePeakTorque = 0.0f;
    float mVehicleAppliedTorqueMultiplier = -1.0f;
    std::vector<float> mVehicleGearTorqueMultipliers;
    std::vector<float> mVehicleGearMinSpeeds;
    std::vector<float> mVehicleGearMaxSpeeds;
    std::vector<float> mVehicleGearMinEngineRpms;
    std::vector<float> mVehicleGearMaxEngineRpms;
    std::vector<PxU32> mVehicleDrivenWheelIndices;
    float mVehicleDriveWheelRadius = 0.0f;
    // Gear selection over the Cyberpunk gear ranges, used in place of the
    // PhysX autobox when the gear speed and engine RPM ranges are present.
    bool mVehicleGameGearbox = false;
    float mVehicleGearChangeCooldown = 0.0f;
    float mVehicleGearCooldownRemaining = 0.0f;
    bool mVehicleGearChangePending = false;
    float mVehicleGearboxGasInput = 0.0f;
    float mVehicleGearboxReverseInput = 0.0f;
    bool mVehicleInAir = true;
    PxVec3 mVehicleSdkLinearVelocityDelta = PxVec3(0.0f);
    PxVec3 mVehicleSdkAngularVelocityDelta = PxVec3(0.0f);
    float mBikeSteerInput = 0.0f;
    float mBikeLeanIntegral = 0.0f;
    float mBikeMaxLean = 0.68f;
    float mBikeLeanP = 2.5f;
    float mBikeLeanI = 0.2f;
    float mBikeLeanD = 0.0f;
    float mBikeTiltSpeed = 1.8f;
    float mBikeTiltReturnSpeed = 1.45f;
    std::vector<std::array<float, 2>> mBikeSpeedToTilt;
    std::vector<std::array<float, 2>> mBikeInputToTilt;
    std::vector<std::array<float, 2>> mBikeSpeedToTiltSpeed;
    struct Cp77WheelState
    {
        PxVec3 centerLocal = PxVec3(0.0f);
        PxVec3 suspensionDirectionLocal = PxVec3(0.0f, 0.0f, -1.0f);
        PxVec3 contactPoint = PxVec3(0.0f);
        PxVec3 contactNormal = PxVec3(0.0f, 0.0f, 1.0f);
        float radius = 0.0f;
        float wheelMass = 0.0f;
        float maxCompression = 0.0f;
        float maxDroop = 0.0f;
        float visualSuspensionLength = 0.0f;
        float visualSuspensionDroop = 0.0f;
        float verticalOffset = 0.0f;
        float springStrength = 0.0f;
        float compressionDamper = 0.0f;
        float reboundDamper = 0.0f;
        float compressionDamperLow = 0.0f;
        float reboundDamperLow = 0.0f;
        float lowRateCompression = 0.0f;
        float highRateCompression = 0.0f;
        float extremeCompressionScalar = 1.0f;
        float frictionCoefficient = 1.0f;
        float frictionLongitudinalMultiplier = 1.0f;
        float frictionLateralMultiplier = 1.0f;
        float rollingResistanceCoefficient = 0.0f;
        float sprungMass = 0.0f;
        float previousCompression = 0.0f;
        float compression = 0.0f;
        float suspensionVelocity = 0.0f;
        float springForce = 0.0f;
        float normalLoad = 0.0f;
        float tireLoad = 0.0f;
        float longitudinalSlip = 0.0f;
        float lateralSlip = 0.0f;
        float longitudinalForce = 0.0f;
        float lateralForce = 0.0f;
        float effectiveFriction = 0.0f;
        float contactStrength = 0.0f;
        float previousDampedForce = 0.0f;
        float swayDisplacement = 0.0f;
        float previousSwayDisplacement = 0.0f;
        float extremeCompressionTimer = 0.0f;
        bool previousCompressionValid = false;
        bool previousDampedForceValid = false;
        bool previousSwayDisplacementValid = false;
        bool extremeCompressionEvent = false;
        bool inContact = false;
    };

    struct Cp77AxleState
    {
        float stiffness = 0.0f;
        float displacementLimit = 0.0f;
        float lengthScalar = 0.0f;
    };

    std::vector<Cp77WheelState> mCp77Wheels;
    std::array<Cp77AxleState, 2> mCp77Axles{};
    bool mCp77WheelSolverEnabled = true;
    float mCp77AntiSwaybarDampingScalar = 1.0f;
    float mCp77ContactIncreaseTime = 0.1f;
    float mCp77ContactDecreaseTime = 0.1f;
    float mCp77TurningRollFactor = 1.0f;
    float mCp77TurningRollWeakContactMul = 1.0f;
    float mCp77TurningRollWeakContactThresholdMin = 0.9f;
    float mCp77TurningRollWeakContactThresholdMax = 0.6f;
    float mCp77SlipRatioMinSpeedThreshold = -1.0f;
    float mCp77SlipRatioCurveScale = 1.0f;
    float mCp77SlipAngleMinSpeedThreshold = -1.0f;
    float mCp77SlipAngleCurveScale = 1.0f;
    float mCp77SurfaceFrictionLongMultiplier = 1.0f;
    float mCp77SurfaceFrictionLateralMultiplier = 1.0f;
    float mCp77RollingResistanceFactor = 0.0095f;
    std::vector<std::array<float, 2>> mCp77LongTractionFront;
    std::vector<std::array<float, 2>> mCp77LongTractionRear;
    std::vector<std::array<float, 2>> mCp77LatTractionFront;
    std::vector<std::array<float, 2>> mCp77LatTractionRear;
    std::vector<std::array<float, 2>> mCp77LongToLatFront;
    std::vector<std::array<float, 2>> mCp77LongToLatRear;
    std::vector<std::array<float, 2>> mCp77LatToLongFront;
    std::vector<std::array<float, 2>> mCp77LatToLongRear;
    uint64_t mVehicleFrictionGeneration = 0;

    void setupVehicleBuffers(PxU32 wheelCount);
    void adoptPowertrain(const VehiclePowertrain& powertrain,
                         const float* wheelRadii);
    void applyDynamicState(const py::dict& state);
    void rebuildVehicleFrictionPairs();
    PxU32 addVehicleChassisShapes(PxRigidDynamic& actor,
                                  const py::dict& params,
                                  const PxFilterData& queryFilter);
    void updateAdaptiveGearRatio();
    void updateGameGearbox(float dt);
    PxU32 gameGearFromSpeed(PxU32 startingGear, float speed) const;
    bool gameGearHasTractionToShiftUp(PxU32 gear, float speed) const;
    void configureCp77WheelSolver(const py::dict& params,
                                    const std::vector<PxVec3>& wheelCenters,
                                    const std::vector<float>& sprungMasses);
    void solveCp77Wheels(float dt);
    void updateCp77WheelVisuals();
    PxVec3 cp77GroundNormal() const;
    auto buildBike(py::dict params) -> uint64_t;
    void updateBikeBalance(float dt);


    PhysXManager& mCore;
};

void registerVehicleBindings(py::module_& module);
