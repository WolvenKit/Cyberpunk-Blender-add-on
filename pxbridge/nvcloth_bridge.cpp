#include "nvcloth_bridge.h"
#include "pxbridge.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <vector>

#include <NvCloth/Allocator.h>
#include <NvClothExt/ClothFabricCooker.h>

#if PXBRIDGE_ENABLE_CUDA
#include <cuda.h>
#endif

using namespace pybind11::literals;
using physx::PxIdentity;
using physx::PxQuat;
using physx::PxTransform;
using physx::PxVec3;
using physx::PxVec4;

namespace
{
constexpr uint32_t NV_FABRIC_MAGIC = 0x4E564346u;
constexpr uint32_t NV_FABRIC_VERSION_LEGACY = 2u;
constexpr uint32_t NV_FABRIC_VERSION = 3u;
constexpr uint32_t NV_ENDIAN_MARKER = 0x01020304u;
constexpr uint32_t NV_FABRIC_BLOCK_COUNT = 10u;
constexpr size_t MAX_FABRIC_FILE_SIZE = size_t(512) << 20;

class NvErrorCallback : public physx::PxErrorCallback
{
public:
  void reportError(physx::PxErrorCode::Enum code, const char* message,
                   const char* file, int line) override
  {
    if (code != physx::PxErrorCode::eDEBUG_INFO &&
        code != physx::PxErrorCode::ePERF_WARNING)
      std::fprintf(stderr, "[NvCloth %d] %s (%s:%d)\n", int(code), message,
                   file ? file : "?", line);
  }
};

class NvAssertHandler : public physx::PxAssertHandler
{
public:
  void operator()(const char* expression, const char* file, int line,
                  bool&) override
  {
    std::fprintf(stderr, "[NvCloth assert] %s (%s:%d)\n", expression,
                 file ? file : "?", line);
  }
};

NvErrorCallback gErrorCallback;
NvAssertHandler gAssertHandler;
physx::PxDefaultAllocator gAllocator;
bool gNvClothInitialized = false;

bool finite(float value) { return std::isfinite(value); }

void requireFinite(float value, const char* name)
{
  if (!finite(value))
    throw py::value_error(std::string(name) + " must be finite");
}

void requireUnit(float value, const char* name)
{
  requireFinite(value, name);
  if (value < 0.0f || value > 1.0f)
    throw py::value_error(std::string(name) + " must be in [0, 1]");
}

void requireExactSize(const std::vector<float>& values, size_t expected,
                      const char* name)
{
  if (values.size() != expected)
    throw py::value_error(std::string(name) + " must contain exactly " +
                          std::to_string(expected) + " values");
  for (float value : values)
    requireFinite(value, name);
}

PxVec3 decodeVec3(const std::vector<float>& values, const char* name)
{
  requireExactSize(values, 3, name);
  return PxVec3(values[0], values[1], values[2]);
}

PxQuat decodeQuat(const std::vector<float>& values, const char* name)
{
  requireExactSize(values, 4, name);
  PxQuat q(values[0], values[1], values[2], values[3]);
  const float magnitude = q.magnitudeSquared();
  if (!finite(magnitude) || magnitude <= 1.0e-12f)
    throw py::value_error(std::string(name) + " must be a nonzero quaternion");
  return q.getNormalized();
}

template <typename T>
nv::cloth::Range<const T> constRange(const std::vector<T>& values)
{
  const T* begin = values.empty() ? nullptr : values.data();
  return nv::cloth::Range<const T>(begin, begin ? begin + values.size() : nullptr);
}

PxTransform decodePose(const std::vector<float>& pose)
{
  requireExactSize(pose, 7, "cloth pose");
  return PxTransform(PxVec3(pose[0], pose[1], pose[2]),
                     decodeQuat({pose[3], pose[4], pose[5], pose[6]},
                                "cloth pose quaternion"));
}

uint32_t fnv1a(const uint8_t* data, size_t size)
{
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < size; ++i)
  {
    hash ^= data[i];
    hash *= 16777619u;
  }
  return hash;
}

class BlobWriter
{
public:
  std::vector<uint8_t> bytes;

  void u32(uint32_t value)
  {
    const size_t offset = bytes.size();
    bytes.resize(offset + sizeof(value));
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
  }

  template <typename T>
  void block(const T* data, size_t count)
  {
    if (count > std::numeric_limits<uint32_t>::max() ||
        count > std::numeric_limits<size_t>::max() / sizeof(T))
      throw std::overflow_error("fabric block size overflow");
    u32(static_cast<uint32_t>(count));
    const size_t byteCount = count * sizeof(T);
    const size_t offset = bytes.size();
    bytes.resize(offset + byteCount);
    if (byteCount)
      std::memcpy(bytes.data() + offset, data, byteCount);
  }
};

class BlobReader
{
public:
  BlobReader(const uint8_t* data, size_t size) : mData(data), mSize(size) {}

  uint32_t u32(const char* name)
  {
    require(sizeof(uint32_t), name);
    uint32_t value = 0;
    std::memcpy(&value, mData + mOffset, sizeof(value));
    mOffset += sizeof(value);
    return value;
  }

  template <typename T>
  std::vector<T> block(const char* name)
  {
    const uint32_t count = u32(name);
    if (count > remaining() / sizeof(T))
      throw py::value_error(std::string("fabric block is truncated: ") + name);
    std::vector<T> values(count);
    const size_t byteCount = static_cast<size_t>(count) * sizeof(T);
    if (byteCount)
      std::memcpy(values.data(), mData + mOffset, byteCount);
    mOffset += byteCount;
    return values;
  }

  const uint8_t* current() const { return mData + mOffset; }
  size_t remaining() const { return mSize - mOffset; }
  size_t offset() const { return mOffset; }

private:
  void require(size_t count, const char* name) const
  {
    if (count > remaining())
      throw py::value_error(std::string("fabric blob is truncated at ") + name);
  }

  const uint8_t* mData = nullptr;
  size_t mSize = 0;
  size_t mOffset = 0;
};

std::vector<char> readBinaryFile(const std::string& path)
{
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file)
    throw py::value_error("unable to open fabric file: " + path);
  const std::streamoff end = file.tellg();
  if (end <= 0 || static_cast<uint64_t>(end) > MAX_FABRIC_FILE_SIZE)
    throw py::value_error("fabric file has an invalid size: " + path);
  std::vector<char> bytes(static_cast<size_t>(end));
  file.seekg(0, std::ios::beg);
  if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())))
    throw py::value_error("failed to read the complete fabric file: " + path);
  return bytes;
}

} // namespace

NvClothManager& getClothManager()
{
  // Never destroyed, for the same reason as getManager(): the bridge manager's shutdown reaches this manager, and
  // static destruction order would leave it already destroyed at process exit.
  static NvClothManager* instance = new NvClothManager();
  return *instance;
}

NvClothManager::NvClothManager() = default;
NvClothManager::~NvClothManager() { shutdown(); }

void NvClothManager::requireIdle(const char* operation) const
{
  if (!isInitialized())
    throw std::runtime_error(std::string(operation) +
                             " requires an initialized NvCloth runtime");
  if (mStepInFlight)
    throw std::runtime_error(std::string(operation) +
                             " is not allowed during an NvCloth step");
}

bool NvClothManager::init(bool useCuda, PhysXManager* pxManager)
{
  if (isInitialized())
    return true;
  shutdown();
  if (!pxManager || !pxManager->isInitialized())
  {
    std::fprintf(stderr, "[nvcloth] PhysX must be initialized before NvCloth.\n");
    return false;
  }

  nv::cloth::Factory* factory = nullptr;
  nv::cloth::Solver* solver = nullptr;
  void* cudaContext = nullptr;
  bool cudaEnabled = false;

  try
  {
    if (!gNvClothInitialized)
    {
      nv::cloth::InitializeNvCloth(&gAllocator, &gErrorCallback,
                                   &gAssertHandler, nullptr);
      gNvClothInitialized = true;
    }

#if PXBRIDGE_ENABLE_CUDA
    if (useCuda && cuInit(0) == CUDA_SUCCESS)
    {
      CUdevice device;
      CUcontext context = nullptr;
      if (cuDeviceGet(&device, 0) == CUDA_SUCCESS &&
          cuCtxCreate(&context, 0, device) == CUDA_SUCCESS)
      {
        cudaContext = context;
        factory = NvClothCreateFactoryCUDA(context);
        cudaEnabled = factory != nullptr;
        if (!factory)
        {
          cuCtxDestroy(context);
          cudaContext = nullptr;
        }
      }
    }
#else
    (void)useCuda;
#endif

    if (!factory)
    {
      factory = NvClothCreateFactoryCPU();
      cudaEnabled = false;
    }
    if (!factory)
      throw std::runtime_error("NvCloth factory creation failed");

    solver = factory->createSolver();
    if (!solver)
      throw std::runtime_error("NvCloth solver creation failed");

    mFactory = factory;
    mSolver = solver;
    mCudaContext = cudaContext;
    mCudaEnabled = cudaEnabled;
    mPxManager = pxManager;
    mStepInFlight = false;
    std::printf("[nvcloth] Initialized (%s).\n", mCudaEnabled ? "CUDA" : "CPU");
    return true;
  }
  catch (const std::exception& exc)
  {
    if (solver)
      NV_CLOTH_DELETE(solver);
    if (factory)
      NvClothDestroyFactory(factory);
#if PXBRIDGE_ENABLE_CUDA
    if (cudaContext)
      cuCtxDestroy(static_cast<CUcontext>(cudaContext));
#endif
    std::fprintf(stderr, "[nvcloth] Initialization failed: %s\n", exc.what());
    return false;
  }
}

void NvClothManager::clearSimulationObjects()
{
  if (mStepInFlight && mSolver)
  {
    mSolver->endSimulation();
    mStepInFlight = false;
  }
  for (auto& entry : mClothMap)
  {
    if (mSolver && entry.second.cloth)
      mSolver->removeCloth(entry.second.cloth);
    if (entry.second.cloth)
      NV_CLOTH_DELETE(entry.second.cloth);
  }
  mClothMap.clear();
  for (auto& entry : mFabricMap)
    if (entry.second.fabric)
      entry.second.fabric->decRefCount();
  mFabricMap.clear();
  mNextFabricHandle = 1;
  mLastRecoveredParticleCount = 0;
}

void NvClothManager::reset()
{
  if (!isInitialized())
    return;
  requireIdle("nvcloth_reset");
  clearSimulationObjects();
}

void NvClothManager::shutdown()
{
  clearSimulationObjects();
  if (mSolver)
  {
    NV_CLOTH_DELETE(mSolver);
    mSolver = nullptr;
  }
  if (mFactory)
  {
    NvClothDestroyFactory(mFactory);
    mFactory = nullptr;
  }
#if PXBRIDGE_ENABLE_CUDA
  if (mCudaContext)
  {
    cuCtxDestroy(static_cast<CUcontext>(mCudaContext));
    mCudaContext = nullptr;
  }
#endif
  mCudaEnabled = false;
  mPxManager = nullptr;
  mStepInFlight = false;
}

NvClothManager::ClothRec* NvClothManager::getCloth(uint64_t handle)
{
  const auto it = mClothMap.find(handle);
  return it == mClothMap.end() ? nullptr : &it->second;
}

const NvClothManager::FabricRec* NvClothManager::getFabric(uint64_t handle) const
{
  const auto it = mFabricMap.find(handle);
  return it == mFabricMap.end() ? nullptr : &it->second;
}

py::bytes NvClothManager::cookFabric(const std::vector<float>& verts,
                                     const std::vector<int>& indices,
                                     const std::vector<float>& invMasses,
                                     const std::vector<float>& gravity,
                                     bool useGeodesicTether)
{
  requireIdle("nvcloth_cook_fabric");
  if (verts.empty() || verts.size() % 3 != 0)
    throw py::value_error("cloth vertices must be nonempty XYZ triples");
  const size_t particleCountSize = verts.size() / 3;
  if (particleCountSize > 100000000u)
    throw py::value_error("cloth particle count exceeds the supported limit");
  const uint32_t particleCount = static_cast<uint32_t>(particleCountSize);
  if (invMasses.size() != particleCount)
    throw py::value_error("inverse-mass count must match cloth particle count");
  if (indices.empty() || indices.size() % 3 != 0)
    throw py::value_error("cloth indices must be nonempty triangle triplets");
  if (indices.size() / 3 > std::numeric_limits<uint32_t>::max())
    throw py::value_error("cloth triangle count exceeds the supported limit");
  const PxVec3 gravityVector = decodeVec3(gravity, "cloth gravity");

  std::vector<PxVec4> particles(particleCount);
  uint32_t fixedCount = 0;
  for (uint32_t i = 0; i < particleCount; ++i)
  {
    const float x = verts[i * 3 + 0];
    const float y = verts[i * 3 + 1];
    const float z = verts[i * 3 + 2];
    const float invMass = invMasses[i];
    if (!finite(x) || !finite(y) || !finite(z) || !finite(invMass) || invMass < 0.0f)
      throw py::value_error("cloth vertices and inverse masses must be finite; inverse masses cannot be negative");
    if (invMass == 0.0f)
      ++fixedCount;
    particles[i] = PxVec4(x, y, z, invMass);
  }

  std::vector<uint32_t> validIndices;
  validIndices.reserve(indices.size());
  for (size_t i = 0; i < indices.size(); i += 3)
  {
    const int ia = indices[i];
    const int ib = indices[i + 1];
    const int ic = indices[i + 2];
    if (ia < 0 || ib < 0 || ic < 0 ||
        static_cast<uint32_t>(ia) >= particleCount ||
        static_cast<uint32_t>(ib) >= particleCount ||
        static_cast<uint32_t>(ic) >= particleCount)
      throw py::value_error("cloth triangle index is out of range");
    if (ia == ib || ib == ic || ia == ic)
      continue;
    const PxVec3 a(particles[ia].x, particles[ia].y, particles[ia].z);
    const PxVec3 b(particles[ib].x, particles[ib].y, particles[ib].z);
    const PxVec3 c(particles[ic].x, particles[ic].y, particles[ic].z);
    const float areaSquared = (b - a).cross(c - a).magnitudeSquared();
    if (finite(areaSquared) && areaSquared >= 1.0e-16f)
      validIndices.insert(validIndices.end(), {static_cast<uint32_t>(ia),
                                                static_cast<uint32_t>(ib),
                                                static_cast<uint32_t>(ic)});
  }
  if (validIndices.empty())
    throw py::value_error("cloth fabric contains no valid nondegenerate triangles");
  if (fixedCount == 0 || fixedCount == particleCount)
    useGeodesicTether = false;

  nv::cloth::ClothMeshDesc desc;
  desc.setToDefault();
  desc.points.data = particles.data();
  desc.points.count = particleCount;
  desc.points.stride = sizeof(PxVec4);
  desc.invMasses.data = &particles.data()->w;
  desc.invMasses.count = particleCount;
  desc.invMasses.stride = sizeof(PxVec4);
  desc.triangles.data = validIndices.data();
  desc.triangles.count = static_cast<uint32_t>(validIndices.size() / 3);
  desc.triangles.stride = sizeof(uint32_t) * 3;
  desc.flags = 0;

  nv::cloth::ClothFabricCooker* cooker = NvClothCreateFabricCooker();
  if (!cooker)
    throw std::runtime_error("NvCloth fabric cooker creation failed");
  if (!cooker->cook(desc, gravityVector, useGeodesicTether))
  {
    NV_CLOTH_DELETE(cooker);
    throw std::runtime_error("NvCloth fabric cooking failed");
  }

  try
  {
    const auto cooked = cooker->getCookedData();
    BlobWriter payload;
    payload.block(cooked.mPhaseIndices.begin(), cooked.mPhaseIndices.size());
    payload.block(cooked.mPhaseTypes.begin(), cooked.mPhaseTypes.size());
    payload.block(cooked.mSets.begin(), cooked.mSets.size());
    payload.block(cooked.mRestvalues.begin(), cooked.mRestvalues.size());
    payload.block(cooked.mStiffnessValues.begin(), cooked.mStiffnessValues.size());
    payload.block(cooked.mIndices.begin(), cooked.mIndices.size());
    payload.block(cooked.mAnchors.begin(), cooked.mAnchors.size());
    payload.block(cooked.mTetherLengths.begin(), cooked.mTetherLengths.size());
    payload.block(cooked.mTriangles.begin(), cooked.mTriangles.size());
    payload.block(invMasses.data(), invMasses.size());
    if (payload.bytes.size() > std::numeric_limits<uint32_t>::max() - 28u)
      throw std::overflow_error("fabric payload exceeds the serialized format limit");

    BlobWriter output;
    output.u32(NV_FABRIC_MAGIC);
    output.u32(NV_FABRIC_VERSION);
    output.u32(NV_ENDIAN_MARKER);
    output.u32(static_cast<uint32_t>(28 + payload.bytes.size()));
    output.u32(fnv1a(payload.bytes.data(), payload.bytes.size()));
    output.u32(particleCount);
    output.u32(NV_FABRIC_BLOCK_COUNT);
    output.bytes.insert(output.bytes.end(), payload.bytes.begin(), payload.bytes.end());
    NV_CLOTH_DELETE(cooker);
    return py::bytes(reinterpret_cast<const char*>(output.bytes.data()),
                     output.bytes.size());
  }
  catch (...)
  {
    NV_CLOTH_DELETE(cooker);
    throw;
  }
}

uint64_t NvClothManager::loadFabric(const std::string& data)
{
  requireIdle("nvcloth_load_fabric");
  if (data.size() < 12)
    throw py::value_error("fabric blob is too small");
  if (data.size() > MAX_FABRIC_FILE_SIZE)
    throw py::value_error("fabric blob exceeds the configured size limit");
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(data.data());
  BlobReader reader(bytes, data.size());
  const uint32_t magic = reader.u32("magic");
  const uint32_t version = reader.u32("version");
  if (magic != NV_FABRIC_MAGIC)
    throw py::value_error("fabric blob magic mismatch");

  uint32_t particleCount = 0;
  if (version == NV_FABRIC_VERSION)
  {
    if (reader.u32("endian marker") != NV_ENDIAN_MARKER)
      throw py::value_error("fabric blob endian mismatch");
    const uint32_t totalSize = reader.u32("total size");
    const uint32_t checksum = reader.u32("checksum");
    particleCount = reader.u32("particle count");
    if (reader.u32("block count") != NV_FABRIC_BLOCK_COUNT)
      throw py::value_error("fabric blob block-count mismatch");
    if (totalSize != data.size())
      throw py::value_error("fabric blob size mismatch");
    if (fnv1a(reader.current(), reader.remaining()) != checksum)
      throw py::value_error("fabric blob checksum mismatch");
  }
  else if (version == NV_FABRIC_VERSION_LEGACY)
  {
    particleCount = reader.u32("particle count");
  }
  else
  {
    throw py::value_error("unsupported fabric blob version");
  }
  if (particleCount == 0 || particleCount > 100000000u)
    throw py::value_error("fabric particle count is invalid");

  const auto phaseIndices = reader.block<uint32_t>("phase indices");
  const auto phaseTypes = reader.block<uint32_t>("phase types");
  const auto sets = reader.block<uint32_t>("sets");
  const auto restvalues = reader.block<float>("rest values");
  const auto stiffness = reader.block<float>("stiffness values");
  const auto indices = reader.block<uint32_t>("constraint indices");
  const auto anchors = reader.block<uint32_t>("anchors");
  const auto tetherLengths = reader.block<float>("tether lengths");
  const auto triangles = reader.block<uint32_t>("triangles");
  std::vector<float> invMasses;
  if (version == NV_FABRIC_VERSION)
    invMasses = reader.block<float>("inverse masses");
  if (reader.remaining() != 0)
    throw py::value_error("fabric blob contains trailing data");
  if (!invMasses.empty() && invMasses.size() != particleCount)
    throw py::value_error("fabric inverse-mass count mismatch");
  if (phaseIndices.size() != phaseTypes.size())
    throw py::value_error("fabric phase index/type count mismatch");
  if (sets.empty() || restvalues.empty() || indices.size() != restvalues.size() * 2u)
    throw py::value_error("fabric constraint blocks are inconsistent");
  if (!stiffness.empty() && stiffness.size() != restvalues.size())
    throw py::value_error("fabric stiffness count mismatch");
  if (anchors.size() != tetherLengths.size())
    throw py::value_error("fabric tether count mismatch");
  if (triangles.size() % 3u != 0u)
    throw py::value_error("fabric triangle block is not composed of triplets");
  uint32_t previousSet = 0;
  for (uint32_t setEnd : sets)
  {
    if (setEnd < previousSet || setEnd > restvalues.size())
      throw py::value_error("fabric set offsets are invalid");
    previousSet = setEnd;
  }
  for (uint32_t phase : phaseIndices)
    if (phase >= sets.size())
      throw py::value_error("fabric phase index is out of range");
  for (uint32_t index : indices)
    if (index >= particleCount)
      throw py::value_error("fabric constraint index is out of range");
  for (uint32_t anchor : anchors)
    if (anchor >= particleCount)
      throw py::value_error("fabric tether anchor is out of range");
  for (uint32_t index : triangles)
    if (index >= particleCount)
      throw py::value_error("fabric triangle index is out of range");

  auto rangeU32 = [](const std::vector<uint32_t>& values) {
    const uint32_t* begin = values.empty() ? nullptr : values.data();
    return nv::cloth::Range<const uint32_t>(begin, begin ? begin + values.size() : nullptr);
  };
  auto rangeF32 = [](const std::vector<float>& values) {
    const float* begin = values.empty() ? nullptr : values.data();
    return nv::cloth::Range<const float>(begin, begin ? begin + values.size() : nullptr);
  };

  nv::cloth::Fabric* fabric = mFactory->createFabric(
    particleCount, rangeU32(phaseIndices), rangeU32(sets),
    rangeF32(restvalues), rangeF32(stiffness), rangeU32(indices),
    rangeU32(anchors), rangeF32(tetherLengths), rangeU32(triangles));
  if (!fabric)
    throw std::runtime_error("NvCloth createFabric failed");

  const uint64_t handle = mNextFabricHandle++;
  try
  {
    if (!mFabricMap.emplace(
          handle, FabricRec{fabric, particleCount, phaseTypes,
                            std::move(invMasses), 0u}).second)
      throw std::runtime_error("NvCloth fabric handle collision");
  }
  catch (...)
  {
    fabric->decRefCount();
    throw;
  }
  return handle;
}

void NvClothManager::releaseFabric(uint64_t handle)
{
  requireIdle("nvcloth_release_fabric");
  const auto it = mFabricMap.find(handle);
  if (it == mFabricMap.end())
    throw py::key_error("unknown NvCloth fabric handle");
  if (it->second.liveCloths != 0)
    throw std::runtime_error("fabric is still referenced by a live cloth");
  it->second.fabric->decRefCount();
  mFabricMap.erase(it);
}

py::dict NvClothManager::getFabricInfo(uint64_t handle) const
{
  const FabricRec* fabric = getFabric(handle);
  if (!fabric)
    throw py::key_error("unknown NvCloth fabric handle");
  return py::dict("particles"_a = fabric->numParticles,
                  "phase_types"_a = fabric->phaseTypes,
                  "has_inverse_masses"_a =
                    (fabric->invMasses.size() == fabric->numParticles));
}

bool NvClothManager::saveFabricData(const std::string& path, py::bytes data)
{
  const std::string bytes = data;
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output)
    return false;
  output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  return output.good();
}

py::bytes NvClothManager::loadFabricData(const std::string& path)
{
  try
  {
    const std::vector<char> bytes = readBinaryFile(path);
    return py::bytes(bytes.data(), bytes.size());
  }
  catch (...)
  {
    return py::bytes("");
  }
}

uint64_t NvClothManager::createCloth(uint64_t fabricHandle,
                                     const std::vector<float>& initialParticles,
                                     const std::vector<float>& initialPose)
{
  requireIdle("nvcloth_create_cloth");
  const auto fabricIt = mFabricMap.find(fabricHandle);
  if (fabricIt == mFabricMap.end())
    throw py::key_error("unknown NvCloth fabric handle");
  const uint32_t particleCount = fabricIt->second.numParticles;
  const bool includesMass = initialParticles.size() == size_t(particleCount) * 4;
  const bool xyzOnly = initialParticles.size() == size_t(particleCount) * 3;
  if (!includesMass && !xyzOnly)
    throw py::value_error("initial particles must be exactly Nx3 or Nx4");
  if (xyzOnly && fabricIt->second.invMasses.size() != particleCount)
    throw py::value_error("Nx3 particle input requires inverse masses stored in the fabric blob");

  std::vector<PxVec4> particles(particleCount);
  for (uint32_t i = 0; i < particleCount; ++i)
  {
    const size_t stride = includesMass ? 4 : 3;
    const float x = initialParticles[i * stride + 0];
    const float y = initialParticles[i * stride + 1];
    const float z = initialParticles[i * stride + 2];
    const float w = includesMass ? initialParticles[i * 4 + 3]
                                 : fabricIt->second.invMasses[i];
    if (!finite(x) || !finite(y) || !finite(z) || !finite(w) || w < 0.0f)
      throw py::value_error("initial particles contain invalid values");
    particles[i] = PxVec4(x, y, z, w);
  }

  const PxTransform pose = decodePose(initialPose);
  nv::cloth::Cloth* cloth = mFactory->createCloth(
    nv::cloth::Range<PxVec4>(particles.data(), particles.data() + particles.size()),
    *fabricIt->second.fabric);
  if (!cloth)
    throw std::runtime_error("NvCloth createCloth failed");

  cloth->setTranslation(pose.p);
  cloth->setRotation(pose.q);
  cloth->clearInertia();
  cloth->enableContinuousCollision(true);
  cloth->setCollisionMassScale(20.0f);
  const uint64_t handle = reinterpret_cast<uint64_t>(cloth);
  try
  {
    if (!mClothMap.emplace(handle, ClothRec{cloth, fabricHandle}).second)
      throw std::runtime_error("NvCloth cloth handle collision");
    mSolver->addCloth(cloth);
    ++fabricIt->second.liveCloths;
  }
  catch (...)
  {
    mClothMap.erase(handle);
    NV_CLOTH_DELETE(cloth);
    throw;
  }
  return handle;
}

void NvClothManager::removeCloth(uint64_t handle)
{
  requireIdle("nvcloth_remove_cloth");
  const auto it = mClothMap.find(handle);
  if (it == mClothMap.end())
    throw py::key_error("unknown NvCloth cloth handle");
  const uint64_t fabricHandle = it->second.fabricHandle;
  mSolver->removeCloth(it->second.cloth);
  NV_CLOTH_DELETE(it->second.cloth);
  mClothMap.erase(it);
  auto fabric = mFabricMap.find(fabricHandle);
  if (fabric != mFabricMap.end() && fabric->second.liveCloths)
    --fabric->second.liveCloths;
}

#define CLOTH_OR_THROW(handle, name, operation)                                \
  requireIdle(operation);                                                       \
  ClothRec* name = getCloth(handle);                                             \
  if (!name)                                                                    \
    throw py::key_error("unknown NvCloth cloth handle")

void NvClothManager::setSolverFrequency(uint64_t handle, float hz)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_solver_frequency");
  requireFinite(hz, "solver frequency");
  if (hz <= 0.0f)
    throw py::value_error("solver frequency must be positive");
  cloth->cloth->setSolverFrequency(hz);
}

void NvClothManager::setGravity(uint64_t handle, const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_gravity");
  cloth->cloth->setGravity(decodeVec3(value, "gravity"));
}

void NvClothManager::setDamping(uint64_t handle, const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_damping");
  const PxVec3 vector = decodeVec3(value, "damping");
  if (vector.x < 0 || vector.y < 0 || vector.z < 0)
    throw py::value_error("damping components cannot be negative");
  cloth->cloth->setDamping(vector);
}

void NvClothManager::setLinearDrag(uint64_t handle, const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_linear_drag");
  const PxVec3 vector = decodeVec3(value, "linear drag");
  if (vector.x < 0 || vector.y < 0 || vector.z < 0)
    throw py::value_error("linear drag components cannot be negative");
  cloth->cloth->setLinearDrag(vector);
}

void NvClothManager::setAngularDrag(uint64_t handle, const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_angular_drag");
  const PxVec3 vector = decodeVec3(value, "angular drag");
  if (vector.x < 0 || vector.y < 0 || vector.z < 0)
    throw py::value_error("angular drag components cannot be negative");
  cloth->cloth->setAngularDrag(vector);
}

void NvClothManager::setLinearInertia(uint64_t handle, const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_linear_inertia");
  const PxVec3 vector = decodeVec3(value, "linear inertia");
  if (vector.x < 0 || vector.y < 0 || vector.z < 0)
    throw py::value_error("linear inertia components cannot be negative");
  cloth->cloth->setLinearInertia(vector);
}

void NvClothManager::setAngularInertia(uint64_t handle, const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_angular_inertia");
  const PxVec3 vector = decodeVec3(value, "angular inertia");
  if (vector.x < 0 || vector.y < 0 || vector.z < 0)
    throw py::value_error("angular inertia components cannot be negative");
  cloth->cloth->setAngularInertia(vector);
}

void NvClothManager::setCentrifugalInertia(uint64_t handle,
                                           const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_centrifugal_inertia");
  const PxVec3 vector = decodeVec3(value, "centrifugal inertia");
  if (vector.x < 0 || vector.y < 0 || vector.z < 0)
    throw py::value_error("centrifugal inertia components cannot be negative");
  cloth->cloth->setCentrifugalInertia(vector);
}

void NvClothManager::setStiffnessFrequency(uint64_t handle, float hz)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_stiffness_frequency");
  requireFinite(hz, "stiffness frequency");
  if (hz <= 0.0f)
    throw py::value_error("stiffness frequency must be positive");
  cloth->cloth->setStiffnessFrequency(hz);
}

void NvClothManager::setTetherConstraintScale(uint64_t handle, float scale)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_tether_constraint_scale");
  requireFinite(scale, "tether scale");
  if (scale < 0.0f)
    throw py::value_error("tether scale cannot be negative");
  cloth->cloth->setTetherConstraintScale(scale);
}

void NvClothManager::setTetherConstraintStiffness(uint64_t handle, float value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_tether_constraint_stiffness");
  requireFinite(value, "tether stiffness");
  if (value < 0.0f)
    throw py::value_error("tether stiffness cannot be negative");
  cloth->cloth->setTetherConstraintStiffness(value);
}

void NvClothManager::setSelfCollisionDistance(uint64_t handle, float value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_self_collision_distance");
  requireFinite(value, "self collision distance");
  if (value < 0.0f)
    throw py::value_error("self collision distance cannot be negative");
  cloth->cloth->setSelfCollisionDistance(value);
}

void NvClothManager::setSelfCollisionStiffness(uint64_t handle, float value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_self_collision_stiffness");
  requireFinite(value, "self collision stiffness");
  if (value < 0.0f)
    throw py::value_error("self collision stiffness cannot be negative");
  cloth->cloth->setSelfCollisionStiffness(value);
}

void NvClothManager::setFriction(uint64_t handle, float value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_friction");
  requireFinite(value, "friction");
  if (value < 0.0f)
    throw py::value_error("friction cannot be negative");
  cloth->cloth->setFriction(value);
}

void NvClothManager::enableContinuousCollision(uint64_t handle, bool enabled)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_enable_continuous_collision");
  cloth->cloth->enableContinuousCollision(enabled);
}

void NvClothManager::setCollisionMassScale(uint64_t handle, float scale)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_collision_mass_scale");
  requireFinite(scale, "collision mass scale");
  if (scale < 0.0f)
    throw py::value_error("collision mass scale cannot be negative");
  cloth->cloth->setCollisionMassScale(scale);
}

void NvClothManager::setPhaseConfig(uint64_t handle, uint32_t phaseIndex,
                                    float stiffness, float stiffnessMultiplier,
                                    float compressionLimit, float stretchLimit)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_phase_config");
  const FabricRec* fabric = getFabric(cloth->fabricHandle);
  if (!fabric || phaseIndex >= fabric->phaseTypes.size())
    throw py::value_error("phase index is out of range for the cloth fabric");
  requireFinite(stiffness, "phase stiffness");
  requireFinite(stiffnessMultiplier, "phase stiffness multiplier");
  requireFinite(compressionLimit, "phase compression limit");
  requireFinite(stretchLimit, "phase stretch limit");
  if (stiffness < 0 || stiffnessMultiplier < 0 || compressionLimit <= 0 ||
      stretchLimit <= 0)
    throw py::value_error("phase configuration values are out of range");

  nv::cloth::PhaseConfig config(static_cast<uint16_t>(phaseIndex));
  config.mStiffness = stiffness;
  config.mStiffnessMultiplier = stiffnessMultiplier;
  config.mCompressionLimit = compressionLimit;
  config.mStretchLimit = stretchLimit;
  cloth->cloth->setPhaseConfig(
    nv::cloth::Range<nv::cloth::PhaseConfig>(&config, &config + 1));
}

void NvClothManager::setPhaseConfigs(
  uint64_t handle,
  const std::vector<std::tuple<uint32_t, float, float, float, float>>& entries)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_phase_configs");
  const FabricRec* fabric = getFabric(cloth->fabricHandle);
  if (!fabric)
    throw py::value_error("cloth fabric is not available");
  const size_t phaseCount = fabric->phaseTypes.size();
  if (entries.size() != phaseCount)
    throw py::value_error("phase configs must cover every fabric phase exactly once");

  std::vector<bool> seen(phaseCount, false);
  std::vector<nv::cloth::PhaseConfig> configs;
  configs.reserve(entries.size());
  for (const auto& entry : entries)
  {
    const uint32_t phaseIndex = std::get<0>(entry);
    if (phaseIndex >= phaseCount || seen[phaseIndex])
      throw py::value_error("phase index is out of range or repeated");
    seen[phaseIndex] = true;
    const float stiffness = std::get<1>(entry);
    const float stiffnessMultiplier = std::get<2>(entry);
    const float compressionLimit = std::get<3>(entry);
    const float stretchLimit = std::get<4>(entry);
    requireFinite(stiffness, "phase stiffness");
    requireFinite(stiffnessMultiplier, "phase stiffness multiplier");
    requireFinite(compressionLimit, "phase compression limit");
    requireFinite(stretchLimit, "phase stretch limit");
    if (stiffness < 0 || stiffnessMultiplier < 0 || compressionLimit <= 0 ||
        stretchLimit <= 0)
      throw py::value_error("phase configuration values are out of range");

    nv::cloth::PhaseConfig config(static_cast<uint16_t>(phaseIndex));
    config.mStiffness = stiffness;
    config.mStiffnessMultiplier = stiffnessMultiplier;
    config.mCompressionLimit = compressionLimit;
    config.mStretchLimit = stretchLimit;
    configs.push_back(config);
  }
  cloth->cloth->setPhaseConfig(
    nv::cloth::Range<nv::cloth::PhaseConfig>(configs.data(), configs.data() + configs.size()));
}

void NvClothManager::setDragCoefficient(uint64_t handle, float value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_drag_coefficient");
  requireFinite(value, "drag coefficient");
  if (value < 0.0f)
    throw py::value_error("drag coefficient cannot be negative");
  cloth->cloth->setDragCoefficient(value);
}

void NvClothManager::setLiftCoefficient(uint64_t handle, float value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_lift_coefficient");
  requireFinite(value, "lift coefficient");
  if (value < 0.0f)
    throw py::value_error("lift coefficient cannot be negative");
  cloth->cloth->setLiftCoefficient(value);
}

void NvClothManager::setFluidDensity(uint64_t handle, float value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_fluid_density");
  requireFinite(value, "fluid density");
  if (value < 0.0f)
    throw py::value_error("fluid density cannot be negative");
  cloth->cloth->setFluidDensity(value);
}

void NvClothManager::setWindVelocity(uint64_t handle,
                                     const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_wind_velocity");
  cloth->cloth->setWindVelocity(decodeVec3(value, "wind velocity"));
}

void NvClothManager::setTranslation(uint64_t handle,
                                    const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_translation");
  cloth->cloth->setTranslation(decodeVec3(value, "translation"));
}

void NvClothManager::setRotation(uint64_t handle,
                                 const std::vector<float>& value)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_rotation");
  cloth->cloth->setRotation(decodeQuat(value, "rotation"));
}

void NvClothManager::teleport(uint64_t handle)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_teleport");
  cloth->cloth->teleport(PxVec3(0.0f));
}

void NvClothManager::clearInertia(uint64_t handle)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_clear_inertia");
  cloth->cloth->clearInertia();
}

void NvClothManager::setParticles(uint64_t handle,
                                  const std::vector<float>& particles)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_particles");
  auto current = cloth->cloth->getCurrentParticles();
  auto previous = cloth->cloth->getPreviousParticles();
  const uint32_t count = current.size();
  const bool withMass = particles.size() == size_t(count) * 4;
  const bool xyzOnly = particles.size() == size_t(count) * 3;
  if (!withMass && !xyzOnly)
    throw py::value_error("particles must be exactly Nx3 or Nx4");
  std::vector<PxVec4> validated(count);
  for (uint32_t i = 0; i < count; ++i)
  {
    const size_t stride = withMass ? 4 : 3;
    const float x = particles[i * stride + 0];
    const float y = particles[i * stride + 1];
    const float z = particles[i * stride + 2];
    const float w = withMass ? particles[i * 4 + 3] : current[i].w;
    if (!finite(x) || !finite(y) || !finite(z) || !finite(w) || w < 0.0f)
      throw py::value_error("particles contain invalid values");
    validated[i] = PxVec4(x, y, z, w);
  }
  for (uint32_t i = 0; i < count; ++i)
  {
    current[i] = validated[i];
    previous[i] = validated[i];
  }
}

void NvClothManager::setInvMasses(uint64_t handle,
                                  const std::vector<float>& invMasses)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_inv_masses");
  auto current = cloth->cloth->getCurrentParticles();
  auto previous = cloth->cloth->getPreviousParticles();
  if (invMasses.size() != current.size())
    throw py::value_error("inverse-mass count must match particle count");
  for (float value : invMasses)
    if (!finite(value) || value < 0.0f)
      throw py::value_error("inverse masses must be finite and nonnegative");
  for (uint32_t i = 0; i < current.size(); ++i)
  {
    current[i].w = invMasses[i];
    previous[i].w = invMasses[i];
  }
}

void NvClothManager::setMotionConstraints(
  uint64_t handle, const std::vector<float>& constraints)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_motion_constraints");
  const uint32_t particleCount = cloth->cloth->getNumParticles();
  if (constraints.size() != size_t(particleCount) * 4)
    throw py::value_error("motion constraints must contain one XYZR record per particle");
  cloth->motionConstraintBuffer.resize(particleCount);
  for (uint32_t i = 0; i < particleCount; ++i)
  {
    const float x = constraints[i * 4 + 0];
    const float y = constraints[i * 4 + 1];
    const float z = constraints[i * 4 + 2];
    const float radius = constraints[i * 4 + 3];
    if (!finite(x) || !finite(y) || !finite(z) || !finite(radius) || radius < 0.0f)
      throw py::value_error("motion constraints must contain finite positions and nonnegative radii");
    cloth->motionConstraintBuffer[i] = PxVec4(x, y, z, radius);
  }
  auto target = cloth->cloth->getMotionConstraints();
  if (target.size() != particleCount)
    throw std::runtime_error("NvCloth returned an invalid motion-constraint range");
  std::copy(cloth->motionConstraintBuffer.begin(),
            cloth->motionConstraintBuffer.end(), target.begin());
}

void NvClothManager::clearMotionConstraints(uint64_t handle)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_clear_motion_constraints");
  cloth->cloth->clearMotionConstraints();
  cloth->motionConstraintBuffer.clear();
}

void NvClothManager::setMotionConstraintScaleBias(uint64_t handle,
                                                   float scale, float bias)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_motion_constraint_scale_bias");
  requireFinite(scale, "motion constraint scale");
  requireFinite(bias, "motion constraint bias");
  if (scale < 0.0f)
    throw py::value_error("motion constraint scale must be nonnegative");
  cloth->cloth->setMotionConstraintScaleBias(scale, bias);
}

void NvClothManager::setMotionConstraintStiffness(uint64_t handle,
                                                   float stiffness)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_motion_constraint_stiffness");
  requireUnit(stiffness, "motion constraint stiffness");
  cloth->cloth->setMotionConstraintStiffness(stiffness);
}

void NvClothManager::setSeparationConstraints(
  uint64_t handle, const std::vector<float>& constraints)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_separation_constraints");
  const uint32_t particleCount = cloth->cloth->getNumParticles();
  if (constraints.size() != size_t(particleCount) * 4)
    throw py::value_error("separation constraints must contain one XYZR record per particle");
  cloth->separationConstraintBuffer.resize(particleCount);
  for (uint32_t i = 0; i < particleCount; ++i)
  {
    const float x = constraints[i * 4 + 0];
    const float y = constraints[i * 4 + 1];
    const float z = constraints[i * 4 + 2];
    const float radius = constraints[i * 4 + 3];
    if (!finite(x) || !finite(y) || !finite(z) || !finite(radius) || radius < 0.0f)
      throw py::value_error("separation constraints must contain finite positions and nonnegative radii");
    cloth->separationConstraintBuffer[i] = PxVec4(x, y, z, radius);
  }
  auto target = cloth->cloth->getSeparationConstraints();
  if (target.size() != particleCount)
    throw std::runtime_error("NvCloth returned an invalid separation-constraint range");
  std::copy(cloth->separationConstraintBuffer.begin(),
            cloth->separationConstraintBuffer.end(), target.begin());
}

void NvClothManager::clearSeparationConstraints(uint64_t handle)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_clear_separation_constraints");
  cloth->cloth->clearSeparationConstraints();
  cloth->separationConstraintBuffer.clear();
}

py::array_t<float> NvClothManager::getParticles(uint64_t handle)
{
  requireIdle("nvcloth_get_particles");
  ClothRec* cloth = getCloth(handle);
  if (!cloth)
    throw py::key_error("unknown NvCloth cloth handle");
  auto particles = cloth->cloth->getCurrentParticles();
  py::array_t<float> result(std::vector<py::ssize_t>{
    static_cast<py::ssize_t>(particles.size()), py::ssize_t(4)});
  if (particles.size())
    std::memcpy(result.mutable_data(), &particles[0],
                particles.size() * sizeof(PxVec4));
  return result;
}

py::array_t<float> NvClothManager::getVelocities(uint64_t handle)
{
  requireIdle("nvcloth_get_velocities");
  ClothRec* cloth = getCloth(handle);
  if (!cloth)
    throw py::key_error("unknown NvCloth cloth handle");
  auto current = cloth->cloth->getCurrentParticles();
  auto previous = cloth->cloth->getPreviousParticles();
  const float dt = cloth->cloth->getPreviousIterationDt();
  const float inverseDt = dt > 0.0f ? 1.0f / dt : 0.0f;
  py::array_t<float> result(std::vector<py::ssize_t>{
    static_cast<py::ssize_t>(current.size()), py::ssize_t(3)});
  float* output = result.mutable_data();
  for (uint32_t i = 0; i < current.size(); ++i)
  {
    output[i * 3 + 0] = (current[i].x - previous[i].x) * inverseDt;
    output[i * 3 + 1] = (current[i].y - previous[i].y) * inverseDt;
    output[i * 3 + 2] = (current[i].z - previous[i].z) * inverseDt;
  }
  return result;
}

void NvClothManager::setSpheres(uint64_t handle,
                                const std::vector<float>& spheres)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_spheres");
  if (spheres.size() % 4 != 0 || spheres.size() / 4 > 32)
    throw py::value_error("sphere data must contain at most 32 XYZR records");
  const uint32_t requested = static_cast<uint32_t>(spheres.size() / 4);
  const uint32_t oldSlots = std::max<uint32_t>(
    cloth->nativeSphereSlotCount, cloth->cloth->getNumSpheres());
  const uint32_t targetSlots = std::max(oldSlots, requested);
  cloth->sphereBuffer.assign(targetSlots, PxVec4(0.0f));
  for (uint32_t i = 0; i < requested; ++i)
  {
    const float x = spheres[i * 4 + 0];
    const float y = spheres[i * 4 + 1];
    const float z = spheres[i * 4 + 2];
    const float radius = spheres[i * 4 + 3];
    if (!finite(x) || !finite(y) || !finite(z) || !finite(radius) || radius < 0.0f)
      throw py::value_error("sphere collider data contains invalid values");
    cloth->sphereBuffer[i] = PxVec4(x, y, z, radius);
  }
  cloth->activeSphereCount = requested;
  cloth->nativeSphereSlotCount = targetSlots;
  if (targetSlots)
    cloth->cloth->setSpheres(
      nv::cloth::Range<PxVec4>(cloth->sphereBuffer.data(),
                               cloth->sphereBuffer.data() + targetSlots),
      0, oldSlots);
}

void NvClothManager::setCapsules(uint64_t handle,
                                 const std::vector<int>& pairs)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_capsules");
  if (pairs.size() % 2 != 0 || pairs.size() / 2 > 32)
    throw py::value_error("capsules must contain at most 32 sphere-index pairs");
  const uint32_t sphereCount = cloth->cloth->getNumSpheres();
  const uint32_t oldSlots = cloth->cloth->getNumCapsules();
  cloth->capsuleBuffer.clear();
  cloth->capsuleBuffer.reserve(pairs.size());
  for (size_t i = 0; i < pairs.size(); i += 2)
  {
    const int first = pairs[i];
    const int second = pairs[i + 1];
    if (first < 0 || second < 0 || first == second ||
        static_cast<uint32_t>(first) >= sphereCount ||
        static_cast<uint32_t>(second) >= sphereCount)
      throw py::value_error("capsule references an invalid sphere pair");
    cloth->capsuleBuffer.push_back(static_cast<uint32_t>(first));
    cloth->capsuleBuffer.push_back(static_cast<uint32_t>(second));
  }
  cloth->activeCapsuleCount = static_cast<uint32_t>(pairs.size() / 2);
  const uint32_t targetSlots = std::max(oldSlots, cloth->activeCapsuleCount);
  cloth->nativeCapsuleSlotCount = targetSlots;
  while (cloth->capsuleBuffer.size() < targetSlots * 2u)
  {
    cloth->capsuleBuffer.push_back(0);
    cloth->capsuleBuffer.push_back(0);
  }
  if (targetSlots)
  {
    cloth->cloth->setCapsules(
      nv::cloth::Range<uint32_t>(cloth->capsuleBuffer.data(),
                                 cloth->capsuleBuffer.data() +
                                   cloth->capsuleBuffer.size()),
      0, oldSlots);
    cloth->cloth->enableContinuousCollision(true);
  }
}

void NvClothManager::setPlanes(uint64_t handle,
                               const std::vector<float>& planes,
                               const std::vector<int>& convexMasks)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_planes");
  if (planes.size() % 4 != 0 || planes.size() / 4 > 32)
    throw py::value_error("planes must contain at most 32 XYZD records");
  const uint32_t planeCount = static_cast<uint32_t>(planes.size() / 4);
  cloth->planeBuffer.resize(planeCount);
  for (uint32_t i = 0; i < planeCount; ++i)
  {
    const PxVec3 normal(planes[i * 4], planes[i * 4 + 1], planes[i * 4 + 2]);
    const float distance = planes[i * 4 + 3];
    if (!normal.isFinite() || normal.magnitudeSquared() <= 1.0e-12f ||
        !finite(distance))
      throw py::value_error("plane collider contains invalid values");
    const PxVec3 normalized = normal.getNormalized();
    cloth->planeBuffer[i] = PxVec4(normalized.x, normalized.y, normalized.z,
                                   distance / normal.magnitude());
  }
  cloth->convexBuffer.resize(convexMasks.size());
  const uint32_t validMask = planeCount == 32 ? 0xffffffffu
                                               : ((uint32_t(1) << planeCount) - 1u);
  for (size_t i = 0; i < convexMasks.size(); ++i)
  {
    if (convexMasks[i] < 0 ||
        (static_cast<uint32_t>(convexMasks[i]) & ~validMask) != 0)
      throw py::value_error("convex mask references an unavailable plane");
    cloth->convexBuffer[i] = static_cast<uint32_t>(convexMasks[i]);
  }
  cloth->cloth->setPlanes(
    constRange(cloth->planeBuffer), 0, cloth->cloth->getNumPlanes());
  cloth->cloth->setConvexes(
    constRange(cloth->convexBuffer), 0, cloth->cloth->getNumConvexes());
}

void NvClothManager::setTrianglesDirect(uint64_t handle,
                                        const std::vector<float>& vertices,
                                        const std::vector<int>& indices,
                                        const std::vector<float>& pose)
{
  CLOTH_OR_THROW(handle, cloth, "nvcloth_set_triangles");
  if (vertices.size() % 3 != 0 || indices.size() % 3 != 0)
    throw py::value_error("triangle colliders require XYZ vertices and index triplets");
  const PxTransform transform = decodePose(pose);
  if (vertices.size() / 3 > std::numeric_limits<uint32_t>::max())
    throw py::value_error("triangle collider vertex count exceeds the supported limit");
  const uint32_t vertexCount = static_cast<uint32_t>(vertices.size() / 3);
  cloth->triBuffer.clear();
  cloth->triBuffer.reserve(indices.size());
  for (int index : indices)
  {
    if (index < 0 || static_cast<uint32_t>(index) >= vertexCount)
      throw py::value_error("triangle collider index is out of range");
    const uint32_t offset = static_cast<uint32_t>(index) * 3;
    const PxVec3 vertex(vertices[offset], vertices[offset + 1],
                        vertices[offset + 2]);
    if (!vertex.isFinite())
      throw py::value_error("triangle collider contains nonfinite vertices");
    cloth->triBuffer.push_back(transform.transform(vertex));
  }
  cloth->cloth->setTriangles(
    constRange(cloth->triBuffer), 0, cloth->cloth->getNumTriangles());
}

void NvClothManager::setTrianglesFromCookedMesh(
  uint64_t handle, const std::string& data, const std::vector<float>& pose)
{
  requireIdle("nvcloth_set_triangles_from_cooked");
  if (!getCloth(handle))
    throw py::key_error("unknown NvCloth cloth handle");
  if (!mPxManager)
    throw std::runtime_error("PhysX manager is unavailable");
  const py::dict geometry = mPxManager->getCookedGeometry("TRIANGLE", data, {});
  setTrianglesDirect(handle,
                     geometry["vertices"].cast<std::vector<float>>(),
                     geometry["indices"].cast<std::vector<int>>(), pose);
}

void NvClothManager::setStabilizationEnabled(bool enabled)
{
  requireIdle("nvcloth_set_stabilization_enabled");
  mStabilizationEnabled = enabled;
  mLastRecoveredParticleCount = 0;
}

void NvClothManager::stabilizeParticles()
{
  constexpr float maxStep = 0.25f;
  constexpr float maxStepSquared = maxStep * maxStep;
  constexpr float maxAbsolute = 100000.0f;
  mLastRecoveredParticleCount = 0;
  for (auto& entry : mClothMap)
  {
    auto current = entry.second.cloth->getCurrentParticles();
    auto previous = entry.second.cloth->getPreviousParticles();
    const uint32_t count = std::min<uint32_t>(current.size(), previous.size());
    for (uint32_t i = 0; i < count; ++i)
    {
      const PxVec4 value = current[i];
      const PxVec4 prior = previous[i];
      const bool valid = finite(value.x) && finite(value.y) && finite(value.z) &&
                         std::fabs(value.x) < maxAbsolute &&
                         std::fabs(value.y) < maxAbsolute &&
                         std::fabs(value.z) < maxAbsolute;
      if (!valid)
      {
        current[i] = PxVec4(prior.x, prior.y, prior.z, value.w);
        ++mLastRecoveredParticleCount;
        continue;
      }
      const PxVec3 delta(value.x - prior.x, value.y - prior.y,
                         value.z - prior.z);
      const float distanceSquared = delta.magnitudeSquared();
      if (distanceSquared > maxStepSquared)
      {
        const PxVec3 corrected = PxVec3(prior.x, prior.y, prior.z) +
                                 delta * (maxStep / std::sqrt(distanceSquared));
        current[i] = PxVec4(corrected.x, corrected.y, corrected.z, value.w);
        ++mLastRecoveredParticleCount;
      }
    }
  }
}

py::dict NvClothManager::getColliderCounts(uint64_t handle)
{
  requireIdle("nvcloth_get_collider_counts");
  ClothRec* cloth = getCloth(handle);
  if (!cloth)
    throw py::key_error("unknown NvCloth cloth handle");
  return py::dict(
    "spheres"_a = cloth->activeSphereCount,
    "sphere_slots"_a = cloth->nativeSphereSlotCount,
    "capsules"_a = cloth->activeCapsuleCount,
    "capsule_slots"_a = cloth->nativeCapsuleSlotCount,
    "triangles"_a = static_cast<uint32_t>(cloth->cloth->getNumTriangles()),
    "planes"_a = static_cast<uint32_t>(cloth->cloth->getNumPlanes()),
    "convexes"_a = static_cast<uint32_t>(cloth->cloth->getNumConvexes()),
    "virtual_capsules"_a = 0u,
    "virtual_spheres"_a = 0u,
    "avatar_mesh_triangles"_a = 0u);
}

void NvClothManager::beginStep(float dt)
{
  requireIdle("nvcloth_begin_step");
  requireFinite(dt, "dt");
  if (dt <= 0.0f || dt > 1.0f)
    throw py::value_error("dt must be in (0, 1]");
  if (mSolver->getNumCloths() == 0)
    return;
  mSolver->beginSimulation(dt);
  const uint32_t chunks = mSolver->getSimulationChunkCount();
  for (uint32_t i = 0; i < chunks; ++i)
    mSolver->simulateChunk(static_cast<int>(i));
  mStepInFlight = true;
}

void NvClothManager::endStep()
{
  if (!isInitialized())
    throw std::runtime_error("nvcloth_end_step requires an initialized runtime");
  if (!mStepInFlight)
    return;
  mSolver->endSimulation();
  if (mStabilizationEnabled)
    stabilizeParticles();
  else
    mLastRecoveredParticleCount = 0;
  mStepInFlight = false;
}

void registerNvClothBindings(py::module_& module)
{
  module.def("nvcloth_init", [](bool useCuda) {
    return getClothManager().init(useCuda, &getManager());
  }, py::arg("use_cuda") = false);
  module.def("nvcloth_shutdown", []() { getClothManager().shutdown(); });
  module.def("nvcloth_reset", []() { getClothManager().reset(); });
  module.def("nvcloth_is_initialized", []() {
    return getClothManager().isInitialized();
  });
  module.def("nvcloth_is_cuda", []() {
    return getClothManager().isCudaEnabled();
  });
  module.def("nvcloth_is_step_in_flight", []() {
    return getClothManager().isStepInFlight();
  });
  module.def("nvcloth_get_cloth_count", []() {
    return getClothManager().getClothCount();
  });
  module.def("nvcloth_get_fabric_count", []() {
    return getClothManager().getFabricCount();
  });

  module.def("nvcloth_cook_fabric",
             [](const std::vector<float>& vertices,
                const std::vector<int>& indices,
                const std::vector<float>& invMasses,
                const std::vector<float>& gravity, bool tether) {
               return getClothManager().cookFabric(
                 vertices, indices, invMasses, gravity, tether);
             },
             py::arg("vertices"), py::arg("indices"),
             py::arg("inv_masses"), py::arg("gravity"),
             py::arg("use_geodesic_tether") = true);
  module.def("nvcloth_load_fabric", [](const std::string& data) {
    return getClothManager().loadFabric(data);
  });
  module.def("nvcloth_release_fabric", [](uint64_t handle) {
    getClothManager().releaseFabric(handle);
  });
  module.def("nvcloth_get_fabric_info", [](uint64_t handle) {
    return getClothManager().getFabricInfo(handle);
  });
  module.def("nvcloth_save_fabric_data",
             [](const std::string& path, py::bytes data) {
               return NvClothManager::saveFabricData(path, data);
             });
  module.def("nvcloth_load_fabric_data", [](const std::string& path) {
    return NvClothManager::loadFabricData(path);
  });

  module.def("nvcloth_create_cloth",
             [](uint64_t fabric, const std::vector<float>& particles,
                const std::vector<float>& pose) {
               return getClothManager().createCloth(fabric, particles, pose);
             });
  module.def("nvcloth_remove_cloth", [](uint64_t handle) {
    getClothManager().removeCloth(handle);
  });

#define BIND_SCALAR(name, method)                                               \
  module.def(name, [](uint64_t handle, float value) {                           \
    getClothManager().method(handle, value);                                    \
  })
#define BIND_VECTOR(name, method)                                               \
  module.def(name, [](uint64_t handle, const std::vector<float>& value) {        \
    getClothManager().method(handle, value);                                    \
  })

  BIND_SCALAR("nvcloth_set_solver_frequency", setSolverFrequency);
  BIND_VECTOR("nvcloth_set_gravity", setGravity);
  BIND_VECTOR("nvcloth_set_damping", setDamping);
  BIND_VECTOR("nvcloth_set_linear_drag", setLinearDrag);
  BIND_VECTOR("nvcloth_set_angular_drag", setAngularDrag);
  BIND_VECTOR("nvcloth_set_linear_inertia", setLinearInertia);
  BIND_VECTOR("nvcloth_set_angular_inertia", setAngularInertia);
  BIND_VECTOR("nvcloth_set_centrifugal_inertia", setCentrifugalInertia);
  BIND_SCALAR("nvcloth_set_stiffness_frequency", setStiffnessFrequency);
  BIND_SCALAR("nvcloth_set_tether_constraint_scale", setTetherConstraintScale);
  BIND_SCALAR("nvcloth_set_tether_constraint_stiffness", setTetherConstraintStiffness);
  BIND_SCALAR("nvcloth_set_self_collision_distance", setSelfCollisionDistance);
  BIND_SCALAR("nvcloth_set_self_collision_stiffness", setSelfCollisionStiffness);
  BIND_SCALAR("nvcloth_set_friction", setFriction);
  module.def("nvcloth_enable_continuous_collision", [](uint64_t handle, bool enabled) {
    getClothManager().enableContinuousCollision(handle, enabled);
  });
  BIND_SCALAR("nvcloth_set_collision_mass_scale", setCollisionMassScale);
  module.def("nvcloth_set_phase_config",
             [](uint64_t handle, uint32_t phaseIndex, float stiffness,
                float multiplier, float compression, float stretch) {
               getClothManager().setPhaseConfig(
                 handle, phaseIndex, stiffness, multiplier, compression, stretch);
             });
  module.def("nvcloth_set_phase_configs",
             [](uint64_t handle,
                const std::vector<std::tuple<uint32_t, float, float, float, float>>& entries) {
               getClothManager().setPhaseConfigs(handle, entries);
             });

  BIND_SCALAR("nvcloth_set_drag_coefficient", setDragCoefficient);
  BIND_SCALAR("nvcloth_set_lift_coefficient", setLiftCoefficient);
  BIND_SCALAR("nvcloth_set_fluid_density", setFluidDensity);
  BIND_VECTOR("nvcloth_set_wind_velocity", setWindVelocity);
  BIND_VECTOR("nvcloth_set_translation", setTranslation);
  BIND_VECTOR("nvcloth_set_rotation", setRotation);
  module.def("nvcloth_teleport", [](uint64_t handle) {
    getClothManager().teleport(handle);
  });
  module.def("nvcloth_clear_inertia", [](uint64_t handle) {
    getClothManager().clearInertia(handle);
  });

  BIND_VECTOR("nvcloth_set_particles", setParticles);
  BIND_VECTOR("nvcloth_set_inv_masses", setInvMasses);
  BIND_VECTOR("nvcloth_set_motion_constraints", setMotionConstraints);
  module.def("nvcloth_clear_motion_constraints", [](uint64_t handle) {
    getClothManager().clearMotionConstraints(handle);
  });
  module.def("nvcloth_set_motion_constraint_scale_bias",
             [](uint64_t handle, float scale, float bias) {
               getClothManager().setMotionConstraintScaleBias(handle, scale, bias);
             });
  BIND_SCALAR("nvcloth_set_motion_constraint_stiffness", setMotionConstraintStiffness);
  BIND_VECTOR("nvcloth_set_separation_constraints", setSeparationConstraints);
  module.def("nvcloth_clear_separation_constraints", [](uint64_t handle) {
    getClothManager().clearSeparationConstraints(handle);
  });
  module.def("nvcloth_get_particles", [](uint64_t handle) {
    return getClothManager().getParticles(handle);
  });
  module.def("nvcloth_get_velocities", [](uint64_t handle) {
    return getClothManager().getVelocities(handle);
  });

  BIND_VECTOR("nvcloth_set_spheres", setSpheres);
  module.def("nvcloth_set_capsules", [](uint64_t handle,
                                         const std::vector<int>& pairs) {
    getClothManager().setCapsules(handle, pairs);
  });
  module.def("nvcloth_set_planes", [](uint64_t handle,
                                       const std::vector<float>& planes,
                                       const std::vector<int>& masks) {
    getClothManager().setPlanes(handle, planes, masks);
  });
  module.def("nvcloth_set_triangles_from_cooked",
             [](uint64_t handle, const std::string& data,
                const std::vector<float>& pose) {
               getClothManager().setTrianglesFromCookedMesh(handle, data, pose);
             });
  module.def("nvcloth_set_triangles",
             [](uint64_t handle, const std::vector<float>& vertices,
                const std::vector<int>& indices,
                const std::vector<float>& pose) {
               getClothManager().setTrianglesDirect(
                 handle, vertices, indices, pose);
             });
  module.def("nvcloth_get_collider_counts", [](uint64_t handle) {
    return getClothManager().getColliderCounts(handle);
  });

  module.def("nvcloth_set_stabilization_enabled", [](bool enabled) {
    getClothManager().setStabilizationEnabled(enabled);
  });
  module.def("nvcloth_get_stabilization_enabled", []() {
    return getClothManager().getStabilizationEnabled();
  });
  module.def("nvcloth_get_recovered_particle_count", []() {
    return getClothManager().getLastRecoveredParticleCount();
  });

  module.def("nvcloth_begin_step", [](float dt) {
    getClothManager().beginStep(dt);
  });
  module.def("nvcloth_end_step", []() { getClothManager().endStep(); });

#undef BIND_SCALAR
#undef BIND_VECTOR
}
