#include "pxbridge.h"
#include "pxbridge_detail.h"
#include "cooked_data.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <unordered_set>
#include <utility>

#include "garment_solver_bindings.h"
#include "geometry_bindings.h"
#include "extensions/PxCollectionExt.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#if PXBRIDGE_ENABLE_NVCLOTH
#include "nvcloth_bridge.h"
#endif

using namespace pybind11::literals;
using namespace pxbridge_detail;

namespace
{
constexpr size_t MAX_BINARY_FILE_SIZE = size_t(1) << 30;

class SafeErrorCallback : public PxErrorCallback
{
public:
  void reportError(PxErrorCode::Enum code, const char* message,
                   const char* file, int line) override
  {
    if (code != PxErrorCode::eDEBUG_INFO && code != PxErrorCode::ePERF_WARNING)
      std::fprintf(stderr, "[PhysX %d] %s (%s:%d)\n", int(code), message,
                   file ? file : "?", line);
  }
};

SafeErrorCallback gErrorCallback;
PxDefaultAllocator gAllocator;

PxU8* mutableInputBytes(const std::string& data)
{
  // PhysX 3.4 exposes a non-const stream constructor but does not mutate input.
  return const_cast<PxU8*>(reinterpret_cast<const PxU8*>(data.data()));
}

// Refuses cooked shape data whose counts or indices the SDK's loaders would follow past its end
void requireCookedShape(const std::string& type, const std::string& data)
{
  std::string problem;
  if (!cookedShapeFits(type, reinterpret_cast<const std::uint8_t*>(data.data()), data.size(), problem))
    throw py::value_error("cooked " + type + " data was refused: " + problem);
}

std::vector<char> readFileExact(const std::string& path)
{
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file)
    throw py::value_error("unable to open file: " + path);
  const std::streamoff end = file.tellg();
  if (end <= 0)
    throw py::value_error("file is empty: " + path);
  if (static_cast<uint64_t>(end) > MAX_BINARY_FILE_SIZE)
    throw py::value_error("file exceeds the bridge size limit: " + path);
  std::vector<char> data(static_cast<size_t>(end));
  file.seekg(0, std::ios::beg);
  if (!file.read(data.data(), static_cast<std::streamsize>(data.size())))
    throw py::value_error("failed to read complete file: " + path);
  return data;
}
// A scene binary's memory block, whose bytes end against an unreadable page so a damaged file faults there
struct GuardedBlock
{
  void* base = nullptr;
  PxU8* data = nullptr;
};

GuardedBlock allocateGuardedBlock(size_t size)
{
  GuardedBlock block;
  const size_t dataBytes = (size + PX_SERIAL_FILE_ALIGN - 1) & ~size_t(PX_SERIAL_FILE_ALIGN - 1);
#ifdef _WIN32
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  const size_t page = info.dwPageSize;
  const size_t pages = (dataBytes + page - 1) / page;
  block.base = VirtualAlloc(nullptr, (pages + 1) * page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  if (!block.base)
    return GuardedBlock();
  PxU8* guard = static_cast<PxU8*>(block.base) + pages * page;
  DWORD previous = 0;
  if (!VirtualProtect(guard, page, PAGE_NOACCESS, &previous))
  {
    VirtualFree(block.base, 0, MEM_RELEASE);
    return GuardedBlock();
  }
  block.data = guard - dataBytes;
#else
  block.base = std::calloc(1, dataBytes + PX_SERIAL_FILE_ALIGN);
  if (!block.base)
    return GuardedBlock();
  const size_t address = reinterpret_cast<size_t>(block.base);
  block.data = reinterpret_cast<PxU8*>((address + PX_SERIAL_FILE_ALIGN - 1) & ~size_t(PX_SERIAL_FILE_ALIGN - 1));
#endif
  return block;
}

void releaseGuardedBlock(void* base)
{
#ifdef _WIN32
  if (base)
    VirtualFree(base, 0, MEM_RELEASE);
#else
  std::free(base);
#endif
}

constexpr size_t kBinaryHeaderWords = 6;

// The magic, version, build, platform and padding words this SDK writes, read from an empty collection's binary
bool sdkBinaryHeader(PxSerializationRegistry& registry, PxU32 (&header)[kBinaryHeaderWords])
{
  PxCollection* empty = PxCreateCollection();
  if (!empty)
    return false;
  PxDefaultMemoryOutputStream stream;
  const bool written = PxSerialization::serializeCollectionToBinary(stream, *empty, registry);
  empty->release();
  if (!written || stream.getSize() < sizeof(header))
    return false;
  std::memcpy(header, stream.getData(), sizeof(header));
  return true;
}

struct BinaryManifestEntry
{
  PxU32 offset;
  PxType type;
};
struct BinaryExportReference
{
  PxU64 id;
  PxU32 objectIndex;
};
struct BinaryPointerReference
{
  size_t reference;
  PxU32 kind;
  PxU32 objectIndex;
};
struct BinaryIndexReference
{
  PxU32 reference;
  PxU32 kind;
  PxU32 objectIndex;
};
static_assert(sizeof(BinaryManifestEntry) == 8, "binary collection manifest entry");
static_assert(sizeof(BinaryExportReference) == 16, "binary collection export reference");
static_assert(sizeof(BinaryPointerReference) == 16, "binary collection pointer reference");
static_assert(sizeof(BinaryIndexReference) == 12, "binary collection index reference");
constexpr size_t kImportReferenceBytes = 16;
// The object index bit that marks an import reference rather than a manifest entry.
constexpr PxU32 kExternalObjectIndex = 1u << 31;

// Whether a scene binary's header, tables and objects fit its bytes, agree and name what the bridge can read
bool sceneBinaryFits(const PxU8* data, size_t size, const PxU32 (&expected)[kBinaryHeaderWords],
                     const PxSerializationRegistry& registry, std::string& problem)
{
  PxU32 header[kBinaryHeaderWords];
  if (size < sizeof(header))
  {
    problem = "it is shorter than a binary header";
    return false;
  }
  std::memcpy(header, data, sizeof(header));
  if (header[0] != expected[0] || header[1] != expected[1] || header[2] != expected[2] || header[4] != expected[4])
  {
    problem = "it is not a PhysX 3.4 binary for this platform";
    return false;
  }

  size_t at = sizeof(header);
  const auto align = [&]()
  {
    at = (at + PX_SERIAL_ALIGN - 1) & ~size_t(PX_SERIAL_ALIGN - 1);
    return at <= size;
  };
  const auto read = [&](PxU32& value)
  {
    if (size - at < sizeof(PxU32))
      return false;
    std::memcpy(&value, data + at, sizeof(PxU32));
    at += sizeof(PxU32);
    return true;
  };
  const auto skip = [&](PxU32 count, size_t entryBytes)
  {
    if (uint64_t(count) * entryBytes > uint64_t(size - at))
      return false;
    at += size_t(count) * entryBytes;
    return true;
  };
  const auto table = [&](PxU32& count, size_t& tableAt, size_t entryBytes)
  {
    if (!read(count))
      return false;
    tableAt = at;
    return skip(count, entryBytes);
  };

  PxU32 objects = 0, manifest = 0, objectBytes = 0, imports = 0, exports = 0, pointers = 0, indices = 0;
  if (!align() || !read(objects) || !align() || !read(manifest))
  {
    problem = "it ends inside its object count";
    return false;
  }
  const size_t manifestAt = at;
  size_t exportsAt = 0, pointersAt = 0, indicesAt = 0;
  if (!skip(manifest, sizeof(BinaryManifestEntry)) || !read(objectBytes) ||
      !align() || !read(imports) || !skip(imports, kImportReferenceBytes) ||
      !align() || !table(exports, exportsAt, sizeof(BinaryExportReference)) ||
      !align() || !table(pointers, pointersAt, sizeof(BinaryPointerReference)) ||
      !table(indices, indicesAt, sizeof(BinaryIndexReference)))
  {
    problem = "it ends inside its tables";
    return false;
  }
  if (imports)
  {
    problem = "it refers to objects outside itself";
    return false;
  }
  if (!align() || objectBytes > size - at)
  {
    problem = "it ends inside its objects";
    return false;
  }
  if (manifest != objects)
  {
    problem = "its manifest does not list each object";
    return false;
  }
  const auto manifestEntry = [&](PxU32 index)
  {
    BinaryManifestEntry entry;
    std::memcpy(&entry, data + manifestAt + size_t(index) * sizeof(entry), sizeof(entry));
    return entry;
  };

  // The SDK creates the objects one after another, each in a slot of its class size rounded up to PX_SERIAL_ALIGN,
  // but resolves references through the manifest offsets: an offset off that layout points into another object.
  const PxU8* objectData = data + at;
  size_t slot = 0;
  for (PxU32 index = 0; index < manifest; ++index)
  {
    const BinaryManifestEntry entry = manifestEntry(index);
    const PxSerializer* serializer = registry.getSerializer(entry.type);
    if (!serializer)
    {
      problem = "it holds an object the bridge cannot read";
      return false;
    }
    const size_t slotBytes = (serializer->getClassSize() + PX_SERIAL_ALIGN - 1) & ~size_t(PX_SERIAL_ALIGN - 1);
    if (entry.offset % PX_SERIAL_ALIGN || entry.offset >= objectBytes || objectBytes - entry.offset < slotBytes)
    {
      problem = "an object lies outside its object data";
      return false;
    }
    if (entry.offset != slot)
    {
      problem = "its manifest does not match the layout of its objects";
      return false;
    }
    if (reinterpret_cast<const PxBase*>(objectData + entry.offset)->getConcreteType() != entry.type)
    {
      problem = "it holds an object the bridge cannot read";
      return false;
    }
    slot += slotBytes;
  }
  if (slot != objectBytes)
  {
    problem = "its manifest does not match the layout of its objects";
    return false;
  }

  // Every reference names one of the binary's own objects by its manifest index, which the SDK follows unchecked.
  // A material index must name a material: a shape takes whatever it names for one.
  const auto namesOwnObject = [&](PxU32 objectIndex, PxU32 kind)
  {
    if (objectIndex & kExternalObjectIndex)
      problem = "it refers to objects outside itself";
    else if (objectIndex >= manifest)
      problem = "a reference names an object it does not hold";
    else if (kind == PX_SERIAL_REF_KIND_MATERIAL_IDX && manifestEntry(objectIndex).type != PxConcreteType::eMATERIAL)
      problem = "a material reference names an object that is not a material";
    else
      return true;
    return false;
  };
  for (PxU32 index = 0; index < exports; ++index)
  {
    BinaryExportReference reference;
    std::memcpy(&reference, data + exportsAt + size_t(index) * sizeof(reference), sizeof(reference));
    if (!namesOwnObject(reference.objectIndex, PX_SERIAL_REF_KIND_PXBASE))
      return false;
  }
  for (PxU32 index = 0; index < pointers; ++index)
  {
    BinaryPointerReference reference;
    std::memcpy(&reference, data + pointersAt + size_t(index) * sizeof(reference), sizeof(reference));
    if (!namesOwnObject(reference.objectIndex, reference.kind))
      return false;
  }
  for (PxU32 index = 0; index < indices; ++index)
  {
    BinaryIndexReference reference;
    std::memcpy(&reference, data + indicesAt + size_t(index) * sizeof(reference), sizeof(reference));
    if (!namesOwnObject(reference.objectIndex, reference.kind))
      return false;
  }
  return true;
}

// Whether a collection read from a binary of size bytes writes back to the same length
bool writesBackWhole(PxCollection& collection, PxSerializationRegistry& registry, size_t size)
{
  // A binary cut short inside its last objects' data was read with the zero padding before the guard page and
  // writes back longer.
  PxDefaultMemoryOutputStream stream;
  return PxSerialization::serializeCollectionToBinary(stream, collection, registry, nullptr, true) &&
         size_t(stream.getSize()) == size;
}

// Whether call faulted reading memory, so a damaged binary is refused instead of ending the process
#ifdef _WIN32
template <typename Call>
bool faultsReading(Call&& call)
{
  __try
  {
    call();
    return false;
  }
  __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
  {
    return true;
  }
}
#else
template <typename Call>
bool faultsReading(Call&& call)
{
  call();
  return false;
}
#endif

// Collision layer filtering over Cyberpunk filter data, where a shape with an empty filter collides with everything
PxFilterFlags previewFilterShader(PxFilterObjectAttributes attributes0, PxFilterData filter0,
                                  PxFilterObjectAttributes attributes1, PxFilterData filter1,
                                  PxPairFlags& pairFlags, const void*, PxU32)
{
  const uint64_t type0 = filterTypeMask(filter0), mask0 = filterCollisionMask(filter0);
  const uint64_t type1 = filterTypeMask(filter1), mask1 = filterCollisionMask(filter1);
  const bool unfiltered = (type0 == 0 && mask0 == 0) || (type1 == 0 && mask1 == 0);
  const bool trigger0 = PxFilterObjectIsTrigger(attributes0);
  if (trigger0 || PxFilterObjectIsTrigger(attributes1))
  {
    const uint64_t triggerMask = trigger0 ? mask0 : mask1;
    const uint64_t activatorType = trigger0 ? type1 : type0;
    if (!unfiltered && (triggerMask & activatorType) == 0)
      return PxFilterFlag::eSUPPRESS;
    pairFlags = PxPairFlag::eTRIGGER_DEFAULT;
    return PxFilterFlags();
  }
  if (!unfiltered && ((type0 & mask1) | (type1 & mask0)) == 0)
    return PxFilterFlag::eSUPPRESS;
  pairFlags = PxPairFlag::eCONTACT_DEFAULT;
  return PxFilterFlags();
}
} // namespace

PhysXManager::PhysXManager() = default;
PhysXManager::~PhysXManager() { shutdown(); }

void PhysXManager::requireIdle(const char* operation) const
{
  if (!isInitialized())
    throw std::runtime_error(std::string(operation) + ": pxbridge is not initialized");
  if (mStepInFlight)
    throw std::runtime_error(std::string(operation) +
                             ": unavailable while simulation is in flight");
}

bool PhysXManager::createScene()
{
  if (!mPhysics || !mDispatcher)
    return false;
  PxSceneDesc sceneDesc(mPhysics->getTolerancesScale());
  sceneDesc.gravity = mGravity;
  sceneDesc.cpuDispatcher = mDispatcher;
  sceneDesc.filterShader = previewFilterShader;
  sceneDesc.flags |= PxSceneFlag::eENABLE_ACTIVE_ACTORS;
  mScene = mPhysics->createScene(sceneDesc);
  return mScene != nullptr;
}

bool PhysXManager::init()
{
  if (isInitialized())
    return true;
  if (mFoundation || mPhysics || mCooking || mScene || mDispatcher ||
      mSerializationRegistry)
    shutdown();

  mFoundation = PxCreateFoundation(PX_FOUNDATION_VERSION, gAllocator,
                                   gErrorCallback);
  if (!mFoundation)
    goto fail;

  {
    PxTolerancesScale scale;
    scale.length = 1.0f;
    scale.speed = 9.81f;

    mPhysics = PxCreatePhysics(PX_PHYSICS_VERSION, *mFoundation, scale);
    if (!mPhysics)
      goto fail;

    if (!PxInitExtensions(*mPhysics, nullptr))
      goto fail;
    mExtensionsInitialized = true;

    mSerializationRegistry =
      PxSerialization::createSerializationRegistry(*mPhysics);
    if (!mSerializationRegistry)
      goto fail;

    if (!PxInitVehicleSDK(*mPhysics, mSerializationRegistry))
      goto fail;
    mVehicleSdkInitialized = true;
    PxVehicleSetBasisVectors(PxVec3(0.0f, 0.0f, 1.0f),
                             PxVec3(0.0f, 1.0f, 0.0f));
    PxVehicleSetUpdateMode(PxVehicleUpdateMode::eVELOCITY_CHANGE);

    PxCookingParams params(scale);
    params.meshPreprocessParams = PxMeshPreprocessingFlag::eWELD_VERTICES;
    params.meshWeldTolerance = 0.05f;
    mCooking = PxCreateCooking(PX_PHYSICS_VERSION, *mFoundation, params);
    if (!mCooking)
      goto fail;
  }

  mDispatcher = PxDefaultCpuDispatcherCreate(2);
  if (!mDispatcher || !createScene())
    goto fail;

  mMaterial = mPhysics->createMaterial(0.5f, 0.5f, 0.6f);
  if (!mMaterial)
    goto fail;

  mStepInFlight = false;
  std::printf("[pxbridge] Initialized.\n");
  return true;

fail:
  std::fprintf(stderr, "!! pxbridge initialization failed\n");
  shutdown();
  return false;
}

void PhysXManager::releaseSerializedImports()
{
  // The objects of a binary live in its memory block, so they are released before the block is.
  for (SerializedImport& item : mSerializedImports)
  {
    PxCollectionExt::releaseObjects(*item.collection);
    item.collection->release();
    releaseGuardedBlock(item.block);
  }
  mSerializedImports.clear();
}

void PhysXManager::keepRefusedRead(PxCollection* collection, void* block)
{
  // Its objects are released where they can be, but a material read from the block may stay in the physics material
  // table whatever happens to them, so the block is kept until PhysX is released. Room for it was reserved first.
  if (collection &&
      faultsReading([&] { PxCollectionExt::releaseObjects(*collection); collection->release(); }))
    std::fprintf(stderr, "!! import_scene could not release a refused scene's objects\n");
  mRefusedBlocks.push_back(block);
}

void PhysXManager::forgetImportedActor(PxRigidActor& actor)
{
  // An imported actor the bridge releases leaves its binary's collection, which would otherwise release it again;
  // its shapes stay there, held for the collection.
  for (SerializedImport& item : mSerializedImports)
  {
    if (item.collection->contains(actor))
    {
      item.collection->remove(actor);
      return;
    }
  }
}

void PhysXManager::clearSceneState()
{
  mVehicles.cleanupVehicle();
  releaseSerializedImports();
  if (mScene)
  {
    mScene->release();
    mScene = nullptr;
  }
  mActorMap.clear();
  ++mMaterialGeneration;
  mVehicles.resetFrictionGeneration();
}

void PhysXManager::shutdown()
{
#if PXBRIDGE_ENABLE_NVCLOTH
  if (mStepInFlight && getClothManager().isStepInFlight())
    getClothManager().endStep();
#endif
  if (mStepInFlight && mScene)
    mScene->fetchResults(true);
  mStepInFlight = false;

#if PXBRIDGE_ENABLE_NVCLOTH
  getClothManager().shutdown();
#endif

  clearSceneState();

  if (mDispatcher)
  {
    mDispatcher->release();
    mDispatcher = nullptr;
  }
  if (mCooking)
  {
    mCooking->release();
    mCooking = nullptr;
  }
  if (mMaterial)
  {
    mMaterial->release();
    mMaterial = nullptr;
  }
  if (mVehicleSdkInitialized)
  {
    PxCloseVehicleSDK(mSerializationRegistry);
    mVehicleSdkInitialized = false;
  }
  if (mSerializationRegistry)
  {
    mSerializationRegistry->release();
    mSerializationRegistry = nullptr;
  }
  if (mExtensionsInitialized)
  {
    PxCloseExtensions();
    mExtensionsInitialized = false;
  }
  if (mPhysics)
  {
    mPhysics->release();
    mPhysics = nullptr;
  }
  // Released only now: PhysX releases the materials left in its material table, some of which live in these blocks.
  for (void* block : mRefusedBlocks)
    releaseGuardedBlock(block);
  mRefusedBlocks.clear();
  if (mFoundation)
  {
    mFoundation->release();
    mFoundation = nullptr;
  }
}

void PhysXManager::reset()
{
  requireIdle("reset");
#if PXBRIDGE_ENABLE_NVCLOTH
  getClothManager().reset();
#endif
  clearSceneState();
  if (!createScene())
    throw std::runtime_error("failed to recreate PhysX scene");
}

void PhysXManager::resetRuntime()
{
  if (mStepInFlight)
    throw std::runtime_error("reset_runtime unavailable during simulation");
  const PxVec3 gravity = mGravity;
  shutdown();
  mGravity = gravity;
  if (!init())
    throw std::runtime_error("failed to reinitialize pxbridge");
}

void PhysXManager::setGravity(float x, float y, float z)
{
  requireIdle("set_gravity");
  requireFinite(x, "gravity.x");
  requireFinite(y, "gravity.y");
  requireFinite(z, "gravity.z");
  mGravity = PxVec3(x, y, z);
  mScene->setGravity(mGravity);
}

bool PhysXManager::exportScene(const std::string& path)
{
  requireIdle("export_scene");
  if (!mSerializationRegistry)
    return false;

  PxCollection* collection = PxCreateCollection();
  if (!collection)
    return false;

  const PxActorTypeFlags actorTypes =
    PxActorTypeFlag::eRIGID_DYNAMIC | PxActorTypeFlag::eRIGID_STATIC;
  const PxU32 actorCount = mScene->getNbActors(actorTypes);
  if (actorCount)
  {
    std::vector<PxActor*> actors(actorCount);
    mScene->getActors(actorTypes, actors.data(), actorCount);
    for (PxActor* actor : actors)
      collection->add(*actor);
  }

  PxSerialization::complete(*collection, *mSerializationRegistry);
  PxDefaultFileOutputStream stream(path.c_str());
  if (!stream.isValid())
  {
    collection->release();
    return false;
  }
  const bool success = PxSerialization::serializeCollectionToBinary(
    stream, *collection, *mSerializationRegistry);
  collection->release();
  return success;
}

bool PhysXManager::importScene(const std::string& path)
{
  requireIdle("import_scene");
  if (!mSerializationRegistry)
    return false;

  std::vector<char> fileData;
  try
  {
    fileData = readFileExact(path);
  }
  catch (const std::exception& exc)
  {
    std::fprintf(stderr, "!! %s\n", exc.what());
    return false;
  }

  PxU32 expectedHeader[kBinaryHeaderWords];
  if (!sdkBinaryHeader(*mSerializationRegistry, expectedHeader))
    return false;
  // Room to keep this block if its read is refused, made before there is a block to lose.
  mRefusedBlocks.reserve(mRefusedBlocks.size() + 1);
  GuardedBlock block = allocateGuardedBlock(fileData.size());
  if (!block.base)
    return false;
  std::memcpy(block.data, fileData.data(), fileData.size());
  std::string problem;
  if (!sceneBinaryFits(block.data, fileData.size(), expectedHeader, *mSerializationRegistry, problem))
  {
    std::fprintf(stderr, "!! import_scene refused %s: %s\n", path.c_str(), problem.c_str());
    releaseGuardedBlock(block.base);
    return false;
  }
  // From here the SDK reads the block in place, and each material joins the physics material table as it is read.
  // A read refused after it starts therefore keeps its block until PhysX itself is released.
  PxCollection* collection = nullptr;
  const auto read = [&]()
  {
    collection = PxSerialization::createCollectionFromBinary(block.data, *mSerializationRegistry);
  };
  if (faultsReading(read))
  {
    std::fprintf(stderr, "!! import_scene refused %s: it ends inside its objects' data\n", path.c_str());
    keepRefusedRead(nullptr, block.base);
    return false;
  }
  if (!collection)
  {
    keepRefusedRead(nullptr, block.base);
    return false;
  }
  bool whole = false;
  if (faultsReading([&] { whole = writesBackWhole(*collection, *mSerializationRegistry, fileData.size()); }) || !whole)
  {
    std::fprintf(stderr, "!! import_scene refused %s: it is not complete\n", path.c_str());
    keepRefusedRead(collection, block.base);
    return false;
  }

  // The actors are found before anything joins the scene, through the SDK's own type test: it is built without RTTI.
  std::vector<PxRigidActor*> actors;
  try
  {
    const PxU32 objectCount = collection->getNbObjects();
    for (PxU32 index = 0; index < objectCount; ++index)
    {
      if (PxRigidActor* actor = collection->getObject(index).is<PxRigidActor>())
        actors.push_back(actor);
    }
    mSerializedImports.reserve(mSerializedImports.size() + 1);
    mActorMap.reserve(mActorMap.size() + actors.size());
  }
  catch (...)
  {
    keepRefusedRead(collection, block.base);
    throw;
  }
  mScene->addCollection(*collection);
  mSerializedImports.push_back({block.base, collection});
  for (PxRigidActor* actor : actors)
    mActorMap[reinterpret_cast<uint64_t>(actor)] = actor;
  ++mMaterialGeneration;
  return true;
}

bool PhysXManager::saveCookedData(const std::string& path, py::bytes data)
{
  const std::string buffer = data;
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  if (!file)
    return false;
  file.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
  return file.good();
}

py::bytes PhysXManager::loadCookedData(const std::string& path)
{
  try
  {
    const std::vector<char> data = readFileExact(path);
    return py::bytes(data.data(), data.size());
  }
  catch (...)
  {
    return py::bytes("");
  }
}

py::bytes PhysXManager::cookMesh(std::string type, std::vector<float> verts,
                                 const std::vector<int>& indices,
                                 int vertLimit)
{
  requireIdle("cook_mesh");
  if (verts.empty() || (verts.size() % 3) != 0)
    throw py::value_error("vertices must be a nonempty flat XYZ array");
  for (float value : verts)
    requireFinite(value, "vertices");

  PxDefaultMemoryOutputStream output;
  if (type == "CONVEX")
  {
    if (vertLimit < 4 || vertLimit > 256)
      throw py::value_error("convex vertex limit must be in [4, 256]");
    PxConvexMeshDesc desc;
    desc.points.count = static_cast<PxU32>(verts.size() / 3);
    desc.points.stride = sizeof(float) * 3;
    desc.points.data = verts.data();
    desc.flags = PxConvexFlag::eCOMPUTE_CONVEX;
    desc.vertexLimit = static_cast<PxU16>(vertLimit);
    if (!mCooking->cookConvexMesh(desc, output))
      throw std::runtime_error("PhysX convex mesh cooking failed");
  }
  else if (type == "TRIANGLE")
  {
    if (indices.empty() || (indices.size() % 3) != 0)
      throw py::value_error("triangle indices must be nonempty triplets");
    const size_t vertexCount = verts.size() / 3;
    for (int index : indices)
      if (index < 0 || static_cast<size_t>(index) >= vertexCount)
        throw py::value_error("triangle index out of range");
    PxTriangleMeshDesc desc;
    desc.points.count = static_cast<PxU32>(vertexCount);
    desc.points.stride = sizeof(float) * 3;
    desc.points.data = verts.data();
    desc.triangles.count = static_cast<PxU32>(indices.size() / 3);
    desc.triangles.stride = sizeof(PxU32) * 3;
    desc.triangles.data = indices.data();
    if (!mCooking->cookTriangleMesh(desc, output))
      throw std::runtime_error("PhysX triangle mesh cooking failed");
  }
  else
  {
    throw py::value_error("mesh type must be CONVEX or TRIANGLE");
  }
  return py::bytes(reinterpret_cast<const char*>(output.getData()),
                   output.getSize());
}

PxGeometryHolder PhysXManager::createGeometryHolder(
  const std::string& type, const std::string& data,
  const std::vector<float>& dims,
  const std::vector<float>& heightfieldScale,
  PxTransform& geometryOffset,
  std::vector<PxBase*>& outResources)
{
  geometryOffset = PxTransform(PxIdentity);
  if (type == "BOX")
  {
    const PxVec3 value = decodeVec3(dims, "box dimensions");
    if (value.x <= 0.0f || value.y <= 0.0f || value.z <= 0.0f)
      throw py::value_error("box half-extents must be positive");
    return PxGeometryHolder(PxBoxGeometry(value.x, value.y, value.z));
  }
  if (type == "SPHERE")
  {
    if (dims.size() != 1 || !std::isfinite(dims[0]) || dims[0] <= 0.0f)
      throw py::value_error("sphere dimensions must contain one positive radius");
    return PxGeometryHolder(PxSphereGeometry(dims[0]));
  }
  if (type == "CAPSULE")
  {
    if (dims.size() != 2 || !std::isfinite(dims[0]) ||
        !std::isfinite(dims[1]) || dims[0] <= 0.0f || dims[1] <= 0.0f)
      throw py::value_error("capsule dimensions must contain positive radius and half-height");
    return PxGeometryHolder(PxCapsuleGeometry(dims[0], dims[1]));
  }
  if (data.empty())
    throw py::value_error(type + " geometry requires cooked data");

  if (type == "CONVEX")
  {
    requireCookedShape(type, data);
    PxDefaultMemoryInputData input(
      mutableInputBytes(data), static_cast<PxU32>(data.size()));
    PxConvexMesh* mesh = mPhysics->createConvexMesh(input);
    if (!mesh)
      throw std::runtime_error("failed to decode cooked convex mesh");
    outResources.push_back(mesh);
    return PxGeometryHolder(PxConvexMeshGeometry(mesh));
  }
  if (type == "TRIANGLE")
  {
    requireCookedShape(type, data);
    PxDefaultMemoryInputData input(
      mutableInputBytes(data), static_cast<PxU32>(data.size()));
    PxTriangleMesh* mesh = mPhysics->createTriangleMesh(input);
    if (!mesh)
      throw std::runtime_error("failed to decode cooked triangle mesh");
    outResources.push_back(mesh);
    return PxGeometryHolder(PxTriangleMeshGeometry(mesh));
  }
  if (type == "HEIGHTFIELD")
  {
    requireExact(heightfieldScale, 3, "heightfield scale");
    const float heightScale = heightfieldScale[0];
    const float rowScale = heightfieldScale[1];
    const float columnScale = heightfieldScale[2];
    if (heightScale <= 0.0f || rowScale <= 0.0f || columnScale <= 0.0f)
      throw py::value_error("heightfield scales must be positive");
    requireCookedShape(type, data);
    PxDefaultMemoryInputData input(
      mutableInputBytes(data), static_cast<PxU32>(data.size()));
    PxHeightField* heightfield = mPhysics->createHeightField(input);
    if (!heightfield)
      throw std::runtime_error("failed to decode cooked heightfield");
    outResources.push_back(heightfield);
    return PxGeometryHolder(PxHeightFieldGeometry(
      heightfield, PxMeshGeometryFlag::eDOUBLE_SIDED,
      heightScale, rowScale, columnScale));
  }
  throw py::value_error("unsupported geometry type: " + type);
}

uint64_t PhysXManager::createActor(std::string actorType,
                                   std::vector<float> actorPose,
                                   py::list shapeList, float mass,
                                   std::vector<float> massLocalPose,
                                   std::vector<float> inertia)
{
  requireIdle("create_actor");
  const PxTransform actorTransform = decodePose(actorPose, "actor pose");
  if (actorType != "STATIC" && actorType != "DYNAMIC" &&
      actorType != "KINEMATIC")
    throw py::value_error("actor type must be STATIC, DYNAMIC, or KINEMATIC");
  requireFinite(mass, "mass");

  PxRigidActor* actor = nullptr;
  if (actorType == "STATIC")
    actor = mPhysics->createRigidStatic(actorTransform);
  else
  {
    auto* dynamic = mPhysics->createRigidDynamic(actorTransform);
    if (dynamic && actorType == "KINEMATIC")
      dynamic->setRigidBodyFlag(PxRigidBodyFlag::eKINEMATIC, true);
    actor = dynamic;
  }
  if (!actor)
    throw std::runtime_error("PhysX actor creation failed");

  std::vector<PxBase*> resources;
  try
  {
    for (py::handle item : shapeList)
    {
      py::dict shapeDef = py::reinterpret_borrow<py::dict>(item);
      const std::string shapeType = shapeDef["type"].cast<std::string>();
      const std::string shapeData = shapeDef["data"].cast<std::string>();
      const auto shapeDims = shapeDef["dims"].cast<std::vector<float>>();
      const auto heightfieldScale =
        shapeDef.contains("heightfield_scale")
          ? shapeDef["heightfield_scale"].cast<std::vector<float>>()
          : std::vector<float>();
      const auto shapePos = shapeDef["pos"].cast<std::vector<float>>();
      const auto shapeRot = shapeDef["rot"].cast<std::vector<float>>();
      const auto materialValues = shapeDef["mat"].cast<std::vector<float>>();
      requireExact(shapePos, 3, "shape position");
      requireExact(shapeRot, 4, "shape rotation");
      requireExact(materialValues, 3, "shape material");
      if (materialValues[0] < 0.0f || materialValues[1] < 0.0f ||
          materialValues[2] < 0.0f)
        throw py::value_error("shape material coefficients must be nonnegative");

      PxTransform geometryOffset(PxIdentity);
      PxGeometryHolder geometry = createGeometryHolder(
        shapeType, shapeData, shapeDims, heightfieldScale,
        geometryOffset, resources);
      PxMaterial* material = mPhysics->createMaterial(
        materialValues[0], materialValues[1], materialValues[2]);
      if (!material)
        throw std::runtime_error("shape material creation failed");
      PxShape* shape = PxRigidActorExt::createExclusiveShape(
        *actor, geometry.any(), *material);
      material->release();
      if (!shape)
        throw std::runtime_error("shape creation failed");

      const PxTransform shapeTransform(
        PxVec3(shapePos[0], shapePos[1], shapePos[2]),
        decodeQuat(shapeRot, "shape rotation"));
      shape->setLocalPose(shapeTransform * geometryOffset);

      if (shapeDef.contains("filter"))
      {
        const ShapeFilter filter =
          decodeShapeFilter(shapeDef["filter"], "shape filter must contain four integers");
        shape->setSimulationFilterData(filter.simulation);
        shape->setQueryFilterData(filter.query);
      }
    }

    if (actor->getNbShapes() == 0)
      throw py::value_error("actor must contain at least one valid shape");

    if (actorType == "DYNAMIC")
    {
      auto* dynamic = static_cast<PxRigidDynamic*>(actor);
      PxRigidBodyExt::updateMassAndInertia(*dynamic, 1.0f);
      if (mass > 0.001f)
        dynamic->setMass(mass);
      if (!massLocalPose.empty())
        dynamic->setCMassLocalPose(PxTransform(
          decodeVec3(massLocalPose, "center of mass")));
      if (!inertia.empty())
      {
        const PxVec3 value = decodeVec3(inertia, "inertia");
        if (value.x <= 0.0f || value.y <= 0.0f || value.z <= 0.0f)
          throw py::value_error("inertia components must be positive");
        dynamic->setMassSpaceInertiaTensor(value);
      }
      if (dynamic->getMass() < 0.0001f)
        dynamic->setMass(1.0f);
    }

    const uint64_t handle = reinterpret_cast<uint64_t>(actor);
    if (!mActorMap.emplace(handle, actor).second)
      throw std::runtime_error("actor handle collision");
    mScene->addActor(*actor);
    for (PxBase* resource : resources)
      resource->release();
    ++mMaterialGeneration;
    return handle;
  }
  catch (...)
  {
    for (PxBase* resource : resources)
      resource->release();
    mActorMap.erase(reinterpret_cast<uint64_t>(actor));
    actor->release();
    throw;
  }
}

void PhysXManager::removeActor(uint64_t handle)
{
  requireIdle("remove_actor");
  if (mVehicles.isChassis(handle))
  {
    mVehicles.cleanupVehicle();
    return;
  }
  auto it = mActorMap.find(handle);
  if (it == mActorMap.end())
    return;
  mScene->removeActor(*it->second);
  forgetImportedActor(*it->second);
  it->second->release();
  mActorMap.erase(it);
  ++mMaterialGeneration;
}

py::dict PhysXManager::computeMassProperties(py::list shapeList,
                                             std::vector<float> densities)
{
  requireIdle("compute_mass_props");
  PxRigidDynamic* actor = mPhysics->createRigidDynamic(PxTransform(PxIdentity));
  if (!actor)
    throw std::runtime_error("temporary mass actor creation failed");
  std::vector<PxBase*> resources;
  try
  {
    for (py::handle item : shapeList)
    {
      py::dict shapeDef = py::reinterpret_borrow<py::dict>(item);
      const std::string type = shapeDef["type"].cast<std::string>();
      const std::string data = shapeDef["data"].cast<std::string>();
      const auto dims = shapeDef["dims"].cast<std::vector<float>>();
      const auto heightfieldScale =
        shapeDef.contains("heightfield_scale")
          ? shapeDef["heightfield_scale"].cast<std::vector<float>>()
          : std::vector<float>();
      const auto pos = shapeDef["pos"].cast<std::vector<float>>();
      const auto rot = shapeDef["rot"].cast<std::vector<float>>();
      requireExact(pos, 3, "shape position");
      requireExact(rot, 4, "shape rotation");
      PxTransform geometryOffset(PxIdentity);
      PxGeometryHolder geometry = createGeometryHolder(
        type, data, dims, heightfieldScale, geometryOffset, resources);
      PxShape* shape = PxRigidActorExt::createExclusiveShape(
        *actor, geometry.any(), *mMaterial);
      if (!shape)
        throw std::runtime_error("temporary mass shape creation failed");
      shape->setLocalPose(PxTransform(
        PxVec3(pos[0], pos[1], pos[2]), decodeQuat(rot, "shape rotation")) *
        geometryOffset);
    }
    const PxU32 shapeCount = actor->getNbShapes();
    if (shapeCount == 0)
      throw py::value_error("mass calculation requires at least one shape");
    // One density per shape, or one for all of them. Anything else is a caller whose list has drifted from its
    // shapes, and padding or dropping entries would give plausible but wrong mass properties.
    if (densities.size() == 1)
      densities.resize(shapeCount, densities.front());
    else if (densities.size() != shapeCount)
      throw py::value_error("expected 1 or " + std::to_string(shapeCount) + " densities, got " +
                            std::to_string(densities.size()));
    for (float density : densities)
      if (!std::isfinite(density) || density <= 0.0f)
        throw py::value_error("densities must be positive finite values");
    if (!PxRigidBodyExt::updateMassAndInertia(
          *actor, densities.data(), static_cast<PxU32>(densities.size())))
      throw std::runtime_error("mass property calculation failed");

    const float mass = actor->getMass();
    const PxVec3 center = actor->getCMassLocalPose().p;
    const PxVec3 inertia = actor->getMassSpaceInertiaTensor();
    actor->release();
    for (PxBase* resource : resources)
      resource->release();
    return py::dict(
      "mass"_a = mass,
      "com"_a = std::vector<float>{center.x, center.y, center.z},
      "inertia"_a = std::vector<float>{inertia.x, inertia.y, inertia.z});
  }
  catch (...)
  {
    actor->release();
    for (PxBase* resource : resources)
      resource->release();
    throw;
  }
}

void PhysXManager::applyForce(uint64_t handle, std::vector<float> force,
                              int mode, bool usePos,
                              const std::vector<float>& pos)
{
  requireIdle("apply_force");
  const PxVec3 value = decodeVec3(force, "force");
  if (mode < int(PxForceMode::eFORCE) || mode > int(PxForceMode::eACCELERATION))
    throw py::value_error("force mode is out of range");
  auto it = mActorMap.find(handle);
  if (it == mActorMap.end() ||
      it->second->getType() != PxActorType::eRIGID_DYNAMIC)
    return;
  auto* actor = static_cast<PxRigidDynamic*>(it->second);
  const auto forceMode = static_cast<PxForceMode::Enum>(mode);
  if (usePos)
    PxRigidBodyExt::addForceAtPos(
      *actor, value, decodeVec3(pos, "force position"), forceMode, true);
  else
    actor->addForce(value, forceMode, true);
}

void PhysXManager::setKinematicTarget(uint64_t handle,
                                      std::vector<float> pos,
                                      std::vector<float> rot)
{
  requireIdle("set_kinematic_target");
  auto it = mActorMap.find(handle);
  if (it == mActorMap.end() ||
      it->second->getType() != PxActorType::eRIGID_DYNAMIC)
    throw py::value_error("kinematic actor handle is invalid");
  auto* actor = static_cast<PxRigidDynamic*>(it->second);
  if (!(actor->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC))
    throw py::value_error("actor is not kinematic");
  actor->setKinematicTarget(PxTransform(
    decodeVec3(pos, "kinematic position"),
    decodeQuat(rot, "kinematic rotation")));
}

py::dict PhysXManager::getCookedGeometry(
  const std::string& type, std::string data,
  const std::vector<float>& heightfieldScale) const
{
  if (data.empty() || !mPhysics)
    return py::dict();
  if (type != "CONVEX" && type != "TRIANGLE" && type != "HEIGHTFIELD")
    throw py::value_error("geometry type must be CONVEX, TRIANGLE, or HEIGHTFIELD");
  requireCookedShape(type, data);
  PxDefaultMemoryInputData input(
    mutableInputBytes(data), static_cast<PxU32>(data.size()));
  std::vector<float> vertices;
  std::vector<int> indices;
  if (type == "CONVEX")
  {
    PxConvexMesh* mesh = mPhysics->createConvexMesh(input);
    if (!mesh)
      return py::dict();
    const PxVec3* sourceVertices = mesh->getVertices();
    vertices.reserve(mesh->getNbVertices() * 3);
    for (PxU32 i = 0; i < mesh->getNbVertices(); ++i)
    {
      vertices.push_back(sourceVertices[i].x);
      vertices.push_back(sourceVertices[i].y);
      vertices.push_back(sourceVertices[i].z);
    }
    const PxU8* indexBuffer = mesh->getIndexBuffer();
    for (PxU32 i = 0; i < mesh->getNbPolygons(); ++i)
    {
      PxHullPolygon polygon;
      mesh->getPolygonData(i, polygon);
      for (PxU32 j = 1; j + 1 < polygon.mNbVerts; ++j)
      {
        indices.push_back(indexBuffer[polygon.mIndexBase]);
        indices.push_back(indexBuffer[polygon.mIndexBase + j]);
        indices.push_back(indexBuffer[polygon.mIndexBase + j + 1]);
      }
    }
    mesh->release();
  }
  else if (type == "TRIANGLE")
  {
    PxTriangleMesh* mesh = mPhysics->createTriangleMesh(input);
    if (!mesh)
      return py::dict();
    const PxVec3* sourceVertices = mesh->getVertices();
    vertices.reserve(mesh->getNbVertices() * 3);
    for (PxU32 i = 0; i < mesh->getNbVertices(); ++i)
    {
      vertices.push_back(sourceVertices[i].x);
      vertices.push_back(sourceVertices[i].y);
      vertices.push_back(sourceVertices[i].z);
    }
    const void* triangles = mesh->getTriangles();
    const PxU32 triangleCount = mesh->getNbTriangles();
    indices.reserve(triangleCount * 3);
    if (mesh->getTriangleMeshFlags() & PxTriangleMeshFlag::e16_BIT_INDICES)
    {
      const auto* source = static_cast<const PxU16*>(triangles);
      for (PxU32 i = 0; i < triangleCount * 3; ++i)
        indices.push_back(source[i]);
    }
    else
    {
      const auto* source = static_cast<const PxU32*>(triangles);
      for (PxU32 i = 0; i < triangleCount * 3; ++i)
        indices.push_back(static_cast<int>(source[i]));
    }
    mesh->release();
  }
  else if (type == "HEIGHTFIELD")
  {
    requireExact(heightfieldScale, 3, "heightfield scale");
    const float heightScale = heightfieldScale[0];
    const float rowScale = heightfieldScale[1];
    const float columnScale = heightfieldScale[2];
    if (heightScale <= 0.0f || rowScale <= 0.0f || columnScale <= 0.0f)
      throw py::value_error("heightfield scales must be positive");
    PxHeightField* heightfield = mPhysics->createHeightField(input);
    if (!heightfield)
      return py::dict();
    const PxU32 rows = heightfield->getNbRows();
    const PxU32 columns = heightfield->getNbColumns();
    if (rows < 2 || columns < 2)
    {
      heightfield->release();
      return py::dict();
    }
    if (heightfield->getSampleStride() != sizeof(PxHeightFieldSample))
    {
      heightfield->release();
      throw std::runtime_error("unsupported PhysX heightfield sample stride");
    }
    const size_t sampleCount = static_cast<size_t>(rows) * columns;
    if (sampleCount > MAX_BINARY_FILE_SIZE / sizeof(PxHeightFieldSample))
    {
      heightfield->release();
      throw py::value_error("heightfield sample count exceeds bridge limits");
    }
    std::vector<PxHeightFieldSample> samples(sampleCount);
    const PxU32 bytesToSave = static_cast<PxU32>(
      sampleCount * sizeof(PxHeightFieldSample));
    if (heightfield->saveCells(samples.data(), bytesToSave) != bytesToSave)
    {
      heightfield->release();
      throw std::runtime_error("failed to read heightfield samples");
    }
    vertices.reserve(sampleCount * 3);
    for (PxU32 row = 0; row < rows; ++row)
    {
      for (PxU32 column = 0; column < columns; ++column)
      {
        const PxHeightFieldSample& sample =
          samples[static_cast<size_t>(row) * columns + column];
        vertices.push_back(static_cast<float>(row) * rowScale);
        vertices.push_back(static_cast<float>(sample.height) * heightScale);
        vertices.push_back(static_cast<float>(column) * columnScale);
      }
    }
    indices.reserve(static_cast<size_t>(rows - 1) * (columns - 1) * 6);
    for (PxU32 row = 0; row + 1 < rows; ++row)
    {
      for (PxU32 column = 0; column + 1 < columns; ++column)
      {
        const PxU32 v00 = row * columns + column;
        const PxU32 v10 = (row + 1) * columns + column;
        const PxU32 v01 = row * columns + column + 1;
        const PxU32 v11 = (row + 1) * columns + column + 1;
        const PxHeightFieldSample& sample =
          samples[static_cast<size_t>(row) * columns + column];
        if (sample.tessFlag())
        {
          indices.insert(indices.end(), {
            static_cast<int>(v00), static_cast<int>(v10), static_cast<int>(v11),
            static_cast<int>(v00), static_cast<int>(v11), static_cast<int>(v01)});
        }
        else
        {
          indices.insert(indices.end(), {
            static_cast<int>(v00), static_cast<int>(v10), static_cast<int>(v01),
            static_cast<int>(v10), static_cast<int>(v11), static_cast<int>(v01)});
        }
      }
    }
    heightfield->release();
  }
  return py::dict("vertices"_a = vertices, "indices"_a = indices);
}

py::dict PhysXManager::cookHeightFieldFromMesh(
  int rows, int cols, std::vector<float> meshVerts,
  std::vector<int> meshIndices)
{
  requireIdle("cook_heightfield_from_mesh");
  if (rows < 2 || cols < 2)
    throw py::value_error("heightfield rows and columns must be at least 2");
  if (meshVerts.empty() || (meshVerts.size() % 3) != 0 ||
      meshIndices.empty() || (meshIndices.size() % 3) != 0)
    throw py::value_error("source mesh arrays are invalid");
  const size_t vertexCount = meshVerts.size() / 3;
  PxVec3 minimum(PX_MAX_F32);
  PxVec3 maximum(-PX_MAX_F32);
  for (size_t index = 0; index < vertexCount; ++index)
  {
    const PxVec3 vertex(meshVerts[index * 3 + 0],
                        meshVerts[index * 3 + 1],
                        meshVerts[index * 3 + 2]);
    if (!vertex.isFinite())
      throw py::value_error("source mesh contains nonfinite vertices");
    minimum.x = std::min(minimum.x, vertex.x);
    minimum.y = std::min(minimum.y, vertex.y);
    minimum.z = std::min(minimum.z, vertex.z);
    maximum.x = std::max(maximum.x, vertex.x);
    maximum.y = std::max(maximum.y, vertex.y);
    maximum.z = std::max(maximum.z, vertex.z);
  }
  for (int index : meshIndices)
    if (index < 0 || static_cast<size_t>(index) >= vertexCount)
      throw py::value_error("source mesh index out of range");
  const float sizeX = maximum.x - minimum.x;
  const float sizeY = maximum.y - minimum.y;
  const float sizeZ = maximum.z - minimum.z;
  if (sizeX <= 1.0e-6f || sizeY <= 1.0e-6f)
    throw py::value_error("heightfield source mesh must span X and Y");
  const float columnScale = sizeX / static_cast<float>(cols - 1);
  const float rowScale = sizeY / static_cast<float>(rows - 1);

  PxTriangleMeshDesc meshDesc;
  meshDesc.points.count = static_cast<PxU32>(vertexCount);
  meshDesc.points.stride = sizeof(float) * 3;
  meshDesc.points.data = meshVerts.data();
  meshDesc.triangles.count = static_cast<PxU32>(meshIndices.size() / 3);
  meshDesc.triangles.stride = sizeof(PxU32) * 3;
  meshDesc.triangles.data = meshIndices.data();
  PxDefaultMemoryOutputStream triangleCooked;
  if (!mCooking->cookTriangleMesh(meshDesc, triangleCooked))
    throw std::runtime_error("source triangle mesh cooking failed");
  PxDefaultMemoryInputData triangleInput(
    triangleCooked.getData(), triangleCooked.getSize());
  PxTriangleMesh* mesh = mPhysics->createTriangleMesh(triangleInput);
  if (!mesh)
    throw std::runtime_error("source triangle mesh creation failed");

  std::vector<float> heights;
  heights.reserve(static_cast<size_t>(rows) * cols);
  const PxTriangleMeshGeometry geometry(mesh);
  const float margin = std::max(sizeZ, 1.0f) + 1.0f;
  const float rayDistance = sizeZ + margin * 2.0f;
  float maxRelativeHeight = 0.0f;
  for (int row = 0; row < rows; ++row)
  {
    for (int col = 0; col < cols; ++col)
    {
      const PxVec3 origin(
        minimum.x + static_cast<float>(col) * columnScale,
        minimum.y + static_cast<float>(row) * rowScale,
        maximum.z + margin);
      PxRaycastHit hit;
      const bool found = PxGeometryQuery::raycast(
        origin, PxVec3(0.0f, 0.0f, -1.0f), geometry,
        PxTransform(PxIdentity), rayDistance,
        PxHitFlag::ePOSITION, 1, &hit);
      const float relativeHeight =
        found ? std::max(0.0f, hit.position.z - minimum.z) : 0.0f;
      heights.push_back(relativeHeight);
      maxRelativeHeight = std::max(maxRelativeHeight, relativeHeight);
    }
  }
  mesh->release();

  const float heightScale = std::max(maxRelativeHeight / 32767.0f, 1.0e-6f);
  const size_t sampleCount = heights.size();
  if (sampleCount > MAX_BINARY_FILE_SIZE / sizeof(PxHeightFieldSample))
    throw py::value_error("heightfield is too large");
  std::vector<PxHeightFieldSample> samples(sampleCount);
  for (size_t index = 0; index < sampleCount; ++index)
  {
    const int quantized = std::max(0, std::min(32767,
      static_cast<int>(std::lround(heights[index] / heightScale))));
    samples[index].height = static_cast<PxI16>(quantized);
    samples[index].materialIndex0 = PxBitAndByte(0);
    samples[index].materialIndex1 = PxBitAndByte(0);
    samples[index].clearTessFlag();
  }

  PxHeightFieldDesc heightfieldDesc;
  heightfieldDesc.nbRows = static_cast<PxU32>(rows);
  heightfieldDesc.nbColumns = static_cast<PxU32>(cols);
  heightfieldDesc.samples.data = samples.data();
  heightfieldDesc.samples.stride = sizeof(PxHeightFieldSample);
  PxDefaultMemoryOutputStream output;
  if (!mCooking->cookHeightField(heightfieldDesc, output))
    throw std::runtime_error("PhysX heightfield cooking failed");

  return py::dict(
    "data"_a = py::bytes(
      reinterpret_cast<const char*>(output.getData()), output.getSize()),
    "height_scale"_a = heightScale,
    "row_scale"_a = rowScale,
    "column_scale"_a = columnScale,
    "local_pos"_a = std::vector<float>{minimum.x, minimum.y, minimum.z},
    "local_rot"_a = std::vector<float>{0.5f, 0.5f, 0.5f, 0.5f},
    "extents"_a = std::vector<float>{sizeX, sizeY, sizeZ});
}


void PhysXManager::startStep(float dt)
{
  requireIdle("start_step");
  requireFinite(dt, "dt");
  if (dt <= 0.0f || dt > 1.0f)
    throw py::value_error("dt must be in (0, 1]");

  mVehicles.updateVehicleBeforeSimulation(dt);
#if PXBRIDGE_ENABLE_NVCLOTH
  if (getClothManager().isInitialized())
    getClothManager().beginStep(dt);
#endif
  mScene->simulate(dt);
  mStepInFlight = true;
}

bool PhysXManager::fetchResults(bool block)
{
  if (!isInitialized())
    throw std::runtime_error("fetch_results: pxbridge is not initialized");
  if (!mStepInFlight)
    throw std::runtime_error("fetch_results called without start_step");
  const bool complete = mScene->fetchResults(block);
  if (!complete)
    return false;
#if PXBRIDGE_ENABLE_NVCLOTH
  if (getClothManager().isStepInFlight())
    getClothManager().endStep();
#endif
  mVehicles.updateVehicleAfterSimulation();
  mStepInFlight = false;
  return true;
}

py::dict PhysXManager::getActivePoses()
{
  requireIdle("get_active_poses");
  py::dict results;
  PxU32 count = 0;
  PxActor** actors = mScene->getActiveActors(count);
  for (PxU32 i = 0; i < count; ++i)
  {
    if (actors[i]->getType() != PxActorType::eRIGID_DYNAMIC)
      continue;
    auto* rigid = static_cast<PxRigidActor*>(actors[i]);
    const PxTransform pose = rigid->getGlobalPose();
    results[py::str(std::to_string(reinterpret_cast<uint64_t>(rigid)))] =
      std::vector<float>{pose.p.x, pose.p.y, pose.p.z,
                         pose.q.x, pose.q.y, pose.q.z, pose.q.w};
  }
  return results;
}

py::dict PhysXManager::getStats()
{
  requireIdle("get_stats");
  py::dict stats;
  stats["actors"] = mActorMap.size();
  stats["step_in_flight"] = mStepInFlight;
  mVehicles.appendStats(stats);
#if PXBRIDGE_ENABLE_NVCLOTH
  stats["cloths"] = getClothManager().getClothCount();
  stats["fabrics"] = getClothManager().getFabricCount();
#endif
  return stats;
}

py::dict PhysXManager::getBuildInfo() const
{
  return py::dict(
    "python"_a = PXBRIDGE_PYTHON_VERSION,
    "physx"_a = "3.4",
    "crt"_a = "/MT",
    "vehicle_state"_a = 21,
    "vehicle_kinds"_a = std::vector<std::string>{"CAR", "BIKE"},
    "vehicle_live_dynamics"_a = true,
    "vehicle_live_powertrain"_a = true,
    "vehicle_state_transfer"_a = true,
    "vehicle_chassis_shapes"_a = true,
    "vehicle_cp77_wheel_mapping"_a = true,
    "vehicle_live_anti_roll"_a = true,
    "vehicle_live_tire_stiffness"_a = true,
    "vehicle_suspension_directions"_a = true,
    "vehicle_cp77_affine_gears"_a = true,
    "vehicle_shape_inertia"_a = true,
    "vehicle_cp77_wheel_solver"_a = true,
    "vehicle_wheel_telemetry"_a = true,
    "vehicle_smoothed_tire_load"_a = true,
    "vehicle_isolated_cp77_forces"_a = true,
    "vehicle_cp77_impulse_timing"_a = true,
    "vehicle_low_speed_friction_clamp"_a = true,
    "vehicle_two_phase_tire_forces"_a = true,
    "vehicle_cp77_traction_curves"_a = true,
    "vehicle_cp77_traction_required"_a = true,
    "vehicle_game_gearbox"_a = true,
    "cooked_shape_validation"_a = true,
    "garment_solver"_a = true,
    "garment_solver_api_version"_a = kGarmentSolverApiVersion,
    "nvcloth"_a = bool(PXBRIDGE_ENABLE_NVCLOTH),
    "cuda"_a = bool(PXBRIDGE_ENABLE_CUDA));
}

PhysXManager& getManager()
{
  // Never destroyed: at process exit the PhysX libraries may already be unloaded, so releasing through them would
  // fault. The add-on releases everything through shutdown() when it unregisters.
  static PhysXManager* instance = new PhysXManager();
  return *instance;
}

PYBIND11_MODULE(pxbridge, m)
{
  m.def("init", []() { return getManager().init(); });
  m.def("shutdown", []() { getManager().shutdown(); });
  m.def("reset", []() { getManager().reset(); });
  m.def("reset_runtime", []() { getManager().resetRuntime(); });
  m.def("set_gravity",
        [](float x, float y, float z) { getManager().setGravity(x, y, z); });

  m.def("cook_mesh", [](std::string type, std::vector<float> vertices,
                         std::vector<int> indices, int limit)
  {
    return getManager().cookMesh(
      std::move(type), std::move(vertices), indices, limit);
  });
  m.def("get_cooked_geometry",
        [](std::string type, std::string data,
           const std::vector<float>& heightfieldScale)
  {
    return getManager().getCookedGeometry(
      type, std::move(data), heightfieldScale);
  }, py::arg("type"), py::arg("data"),
     py::arg("heightfield_scale") = std::vector<float>());
  m.def("cook_heightfield_from_mesh",
        [](int rows, int cols, std::vector<float> vertices,
           std::vector<int> indices)
  {
    return getManager().cookHeightFieldFromMesh(
      rows, cols, std::move(vertices), std::move(indices));
  });

  m.def("save_cooked_data", [](std::string path, const py::bytes& data)
  {
    return PhysXManager::saveCookedData(path, data);
  });
  m.def("load_cooked_data", [](std::string path)
  {
    return PhysXManager::loadCookedData(path);
  });
  m.def("export_scene", [](std::string path)
  {
    return getManager().exportScene(path);
  });
  m.def("import_scene", [](const std::string& path)
  {
    return getManager().importScene(path);
  });

  m.def("create_actor", [](const std::string& type,
                            const std::vector<float>& pose,
                            py::list shapes, float mass,
                            std::vector<float> center,
                            std::vector<float> inertia)
  {
    return getManager().createActor(
      type, pose, std::move(shapes), mass, std::move(center),
      std::move(inertia));
  });
  m.def("remove_actor", [](uint64_t handle)
  {
    getManager().removeActor(handle);
  });
  m.def("apply_force", [](uint64_t handle, const std::vector<float>& force,
                           int mode, bool usePosition,
                           const std::vector<float>& position)
  {
    getManager().applyForce(handle, force, mode, usePosition, position);
  });
  m.def("set_kinematic_target",
        [](uint64_t handle, const std::vector<float>& position,
           const std::vector<float>& rotation)
  {
    getManager().setKinematicTarget(handle, position, rotation);
  });

  m.def("start_step", [](float dt) { getManager().startStep(dt); });
  m.def("fetch_results", [](bool block)
  {
    return getManager().fetchResults(block);
  });
  m.def("get_active_poses", []() { return getManager().getActivePoses(); });
  m.def("compute_mass_props",
        [](const py::list& shapes, const std::vector<float>& densities)
  {
    return getManager().computeMassProperties(shapes, densities);
  });

  m.def("is_initialized", []() { return getManager().isInitialized(); });
  m.def("get_actor_count", []() { return getManager().getActorCount(); });
  registerVehicleBindings(m);
  m.def("get_stats", []() { return getManager().getStats(); });
  m.def("get_build_info", []() { return getManager().getBuildInfo(); });

#if PXBRIDGE_ENABLE_NVCLOTH
  registerNvClothBindings(m);
#endif
  py::module_ garment = m.def_submodule("garment", "CP77 garment authoring solver");
  registerGarmentSolverBindings(garment);
  py::module_ geometry = m.def_submodule(
    "geometry", "Owned CP77 material charts and source-linked boundary compilation");
  registerGeometryBindings(geometry);
}
