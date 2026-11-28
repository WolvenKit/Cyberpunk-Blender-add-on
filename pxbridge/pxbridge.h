#pragma once

#include <cstdint>
#include <array>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "PxPhysicsAPI.h"
#include "pxbridge_vehicle.h"

using namespace physx;
namespace py = pybind11;

class PhysXManager
{
    friend class VehicleSystem;

private:
    PxFoundation* mFoundation = nullptr;
    PxPhysics* mPhysics = nullptr;
    PxCooking* mCooking = nullptr;
    PxScene* mScene = nullptr;
    PxMaterial* mMaterial = nullptr;
    PxDefaultCpuDispatcher* mDispatcher = nullptr;

    PxSerializationRegistry* mSerializationRegistry = nullptr;
    // A scene binary read in place, with its memory block and the collection of its objects
    struct SerializedImport
    {
        void* block = nullptr;
        PxCollection* collection = nullptr;
    };
    std::vector<SerializedImport> mSerializedImports;
    // Memory blocks of scene binaries whose read started and was then refused, kept until PhysX is released.
    std::vector<void*> mRefusedBlocks;

    bool mExtensionsInitialized = false;
    bool mVehicleSdkInitialized = false;
    bool mStepInFlight = false;
    PxVec3 mGravity = PxVec3(0.0f, 0.0f, -9.81f);

    uint64_t mMaterialGeneration = 1;

    std::unordered_map<uint64_t, PxRigidActor*> mActorMap;
    VehicleSystem mVehicles{*this};

    bool createScene();
    void requireIdle(const char* operation) const;
    void releaseSerializedImports();
    void keepRefusedRead(PxCollection* collection, void* block);
    void forgetImportedActor(PxRigidActor& actor);
    void clearSceneState();

    PxGeometryHolder createGeometryHolder(const std::string& type,
                                          const std::string& data,
                                          const std::vector<float>& dims,
                                          const std::vector<float>& heightfieldScale,
                                          PxTransform& geometryOffset,
                                          std::vector<PxBase*>& outResources);

public:
    PhysXManager();
    ~PhysXManager();

    bool init();
    void shutdown();
    void reset();
    void resetRuntime();

    bool isInitialized() const { return mPhysics != nullptr && mScene != nullptr; }
    bool isStepInFlight() const { return mStepInFlight; }
    auto getActorCount() const -> size_t { return mActorMap.size(); }
    VehicleSystem& vehicles() { return mVehicles; }

    void setGravity(float x, float y, float z);

    auto cookMesh(std::string type, std::vector<float> verts,
                  const std::vector<int>& indices, int vertLimit) -> py::bytes;
    auto cookHeightFieldFromMesh(int rows, int cols,
                                 std::vector<float> meshVerts,
                                 std::vector<int> meshIndices) -> py::dict;
    auto getCookedGeometry(const std::string& type,
                           std::string data,
                           const std::vector<float>& heightfieldScale) const -> py::dict;

    static bool saveCookedData(const std::string& path, py::bytes data);
    static py::bytes loadCookedData(const std::string& path);
    bool exportScene(const std::string& path);
    bool importScene(const std::string& path);

    auto computeMassProperties(py::list shapeList,
                               std::vector<float> densities) -> py::dict;

    auto createActor(std::string actorType, std::vector<float> actorPose,
                     py::list shapeList, float mass,
                     std::vector<float> massLocalPose,
                     std::vector<float> inertia) -> uint64_t;
    void removeActor(uint64_t handle);
    void applyForce(uint64_t actorHandle, std::vector<float> force, int mode,
                    bool usePos, const std::vector<float>& pos);
    void setKinematicTarget(uint64_t handle, std::vector<float> pos,
                            std::vector<float> rot);

    void startStep(float dt);
    bool fetchResults(bool block);
    auto getActivePoses() -> py::dict;

    auto getStats() -> py::dict;
    auto getBuildInfo() const -> py::dict;
};

PhysXManager& getManager();
