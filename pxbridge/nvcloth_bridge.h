#pragma once

#include <cstdint>
#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <NvCloth/Callbacks.h>
#include <NvCloth/Cloth.h>
#include <NvCloth/Fabric.h>
#include <NvCloth/Factory.h>
#include <NvCloth/PhaseConfig.h>
#include <NvCloth/Range.h>
#include <NvCloth/Solver.h>

#include <foundation/PxTransform.h>
#include <foundation/PxVec3.h>
#include <foundation/PxVec4.h>

namespace py = pybind11;
class PhysXManager;

class NvClothManager
{
private:
    struct FabricRec
    {
        nv::cloth::Fabric* fabric = nullptr;
        uint32_t numParticles = 0;
        std::vector<uint32_t> phaseTypes;
        std::vector<float> invMasses;
        uint32_t liveCloths = 0;
    };

    struct ClothRec
    {
        nv::cloth::Cloth* cloth = nullptr;
        uint64_t fabricHandle = 0;
        std::vector<physx::PxVec3> triBuffer;
        std::vector<physx::PxVec4> sphereBuffer;
        std::vector<uint32_t> capsuleBuffer;
        std::vector<physx::PxVec4> planeBuffer;
        std::vector<uint32_t> convexBuffer;
        std::vector<physx::PxVec4> motionConstraintBuffer;
        std::vector<physx::PxVec4> separationConstraintBuffer;
        uint32_t activeSphereCount = 0;
        uint32_t nativeSphereSlotCount = 0;
        uint32_t activeCapsuleCount = 0;
        uint32_t nativeCapsuleSlotCount = 0;
    };

    nv::cloth::Factory* mFactory = nullptr;
    nv::cloth::Solver* mSolver = nullptr;
    bool mCudaEnabled = false;
    void* mCudaContext = nullptr;
    PhysXManager* mPxManager = nullptr;
    bool mStepInFlight = false;
    bool mStabilizationEnabled = false;
    uint32_t mLastRecoveredParticleCount = 0;

    std::unordered_map<uint64_t, FabricRec> mFabricMap;
    std::unordered_map<uint64_t, ClothRec> mClothMap;
    uint64_t mNextFabricHandle = 1;

    ClothRec* getCloth(uint64_t handle);
    const FabricRec* getFabric(uint64_t handle) const;
    void requireIdle(const char* operation) const;
    void clearSimulationObjects();
    void stabilizeParticles();

public:
    NvClothManager();
    ~NvClothManager();

    bool init(bool useCuda, PhysXManager* pxManager);
    void shutdown();
    void reset();
    bool isInitialized() const { return mFactory != nullptr && mSolver != nullptr; }
    bool isCudaEnabled() const { return mCudaEnabled; }
    bool isStepInFlight() const { return mStepInFlight; }
    size_t getClothCount() const { return mClothMap.size(); }
    size_t getFabricCount() const { return mFabricMap.size(); }

    auto cookFabric(const std::vector<float>& verts,
                    const std::vector<int>& indices,
                    const std::vector<float>& invMasses,
                    const std::vector<float>& gravity,
                    bool useGeodesicTether) -> py::bytes;
    auto loadFabric(const std::string& data) -> uint64_t;
    void releaseFabric(uint64_t handle);
    auto getFabricInfo(uint64_t handle) const -> py::dict;

    static auto saveFabricData(const std::string& path, py::bytes data) -> bool;
    static auto loadFabricData(const std::string& path) -> py::bytes;

    auto createCloth(uint64_t fabricHandle,
                     const std::vector<float>& initialParticles,
                     const std::vector<float>& initialPose) -> uint64_t;
    void removeCloth(uint64_t handle);

    void setSolverFrequency(uint64_t handle, float hz);
    void setGravity(uint64_t handle, const std::vector<float>& g);
    void setDamping(uint64_t handle, const std::vector<float>& d);
    void setLinearDrag(uint64_t handle, const std::vector<float>& d);
    void setAngularDrag(uint64_t handle, const std::vector<float>& d);
    void setLinearInertia(uint64_t handle, const std::vector<float>& s);
    void setAngularInertia(uint64_t handle, const std::vector<float>& s);
    void setCentrifugalInertia(uint64_t handle, const std::vector<float>& s);
    void setStiffnessFrequency(uint64_t handle, float hz);
    void setTetherConstraintScale(uint64_t handle, float scale);
    void setTetherConstraintStiffness(uint64_t handle, float stiffness);
    void setSelfCollisionDistance(uint64_t handle, float d);
    void setSelfCollisionStiffness(uint64_t handle, float s);
    void setFriction(uint64_t handle, float f);
    void enableContinuousCollision(uint64_t handle, bool enabled);
    void setCollisionMassScale(uint64_t handle, float scale);
    void setPhaseConfig(uint64_t handle, uint32_t phaseIndex,
                        float stiffness, float stiffnessMultiplier,
                        float compressionLimit, float stretchLimit);
    void setPhaseConfigs(
        uint64_t handle,
        const std::vector<std::tuple<uint32_t, float, float, float, float>>& entries);

    void setDragCoefficient(uint64_t handle, float drag);
    void setLiftCoefficient(uint64_t handle, float lift);
    void setFluidDensity(uint64_t handle, float density);
    void setWindVelocity(uint64_t handle, const std::vector<float>& w);

    void setTranslation(uint64_t handle, const std::vector<float>& t);
    void setRotation(uint64_t handle, const std::vector<float>& q);
    void teleport(uint64_t handle);
    void clearInertia(uint64_t handle);

    void setParticles(uint64_t handle, const std::vector<float>& particles);
    void setInvMasses(uint64_t handle, const std::vector<float>& invMasses);
    void setMotionConstraints(uint64_t handle,
                              const std::vector<float>& constraints);
    void clearMotionConstraints(uint64_t handle);
    void setMotionConstraintScaleBias(uint64_t handle,
                                      float scale, float bias);
    void setMotionConstraintStiffness(uint64_t handle, float stiffness);
    void setSeparationConstraints(uint64_t handle,
                                  const std::vector<float>& constraints);
    void clearSeparationConstraints(uint64_t handle);
    auto getParticles(uint64_t handle) -> py::array_t<float>;
    auto getVelocities(uint64_t handle) -> py::array_t<float>;

    void setSpheres(uint64_t handle, const std::vector<float>& spheres);
    void setCapsules(uint64_t handle,
                     const std::vector<int>& sphereIndexPairs);
    void setPlanes(uint64_t handle, const std::vector<float>& planes,
                   const std::vector<int>& convexMasks);
    void setTrianglesFromCookedMesh(uint64_t handle,
                                    const std::string& cookedMeshData,
                                    const std::vector<float>& pose);
    void setTrianglesDirect(uint64_t handle,
                            const std::vector<float>& verts,
                            const std::vector<int>& indices,
                            const std::vector<float>& pose);
    auto getColliderCounts(uint64_t handle) -> py::dict;

    void setStabilizationEnabled(bool enabled);
    bool getStabilizationEnabled() const { return mStabilizationEnabled; }
    uint32_t getLastRecoveredParticleCount() const
    {
        return mLastRecoveredParticleCount;
    }

    void beginStep(float dt);
    void endStep();
};

NvClothManager& getClothManager();
void registerNvClothBindings(py::module_& module);
