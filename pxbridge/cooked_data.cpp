#include "cooked_data.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

namespace pxbridge_detail
{
namespace
{
constexpr std::size_t kSizeLimit = std::size_t(1) << 30;
constexpr std::uint32_t kConvexVersion = 13;
constexpr std::uint32_t kOldestMeshVersion = 10;
constexpr std::uint32_t kMeshVersion = 15;
constexpr std::uint32_t kTreeVersion = 2;
constexpr std::uint32_t kMaterialIndices = 1u << 0;
constexpr std::uint32_t kFaceRemap = 1u << 1;
constexpr std::uint32_t kIndices8 = 1u << 2;
constexpr std::uint32_t kIndices16 = 1u << 3;
constexpr std::uint32_t kAdjacencies = 1u << 4;
constexpr std::uint32_t kGpuData = 1u << 5;
constexpr std::uint32_t kMeshFlags = kMaterialIndices | kFaceRemap | kIndices8 | kIndices16 | kAdjacencies | kGpuData;
constexpr std::uint32_t kMidphaseRTree = 0;
constexpr std::uint32_t kMidphaseBV4 = 1;
constexpr std::uint32_t kEdgeListFlag = 0x8000;
constexpr std::uint8_t kNoPolygon = 0xFF;
constexpr std::size_t kPolygonBytes = 20;
constexpr std::size_t kRTreePageBytes = 112;
constexpr std::uint32_t kRTreePageNodes = 4;
constexpr std::uint32_t kRTreeStack = 128;
constexpr std::size_t kBV4NodeBytes = 16;
constexpr std::uint32_t kBV4BlockNodes = 4;
constexpr std::size_t kBV4ChildWordsAt = 48;
constexpr std::uint32_t kBV4OffsetShift = 11;
constexpr std::uint32_t kBV4Stack = 256;
constexpr std::uint32_t kBV32NodeLimit = 32;
constexpr std::uint32_t kHeightFieldS16 = 1;
constexpr std::size_t kHeightFieldSampleBytes = 4;

class Reader
{
public:
  Reader(const std::uint8_t* data, std::size_t size) : mData(data), mSize(size) {}

  // The next count entries of entryBytes each, or null when they run past the end
  const std::uint8_t* take(std::uint64_t count, std::size_t entryBytes)
  {
    if (count > (mSize - mAt) / entryBytes)
      return nullptr;
    const std::uint8_t* at = mData + mAt;
    mAt += std::size_t(count) * entryBytes;
    return at;
  }
  bool skip(std::uint64_t count, std::size_t entryBytes) { return take(count, entryBytes) != nullptr; }
  bool dword(std::uint32_t& value) { return copy(value); }
  bool real(float& value) { return copy(value); }
  bool tag(const char* expected)
  {
    const std::uint8_t* at = take(1, 4);
    return at && std::memcmp(at, expected, 4) == 0;
  }

private:
  template <typename T>
  bool copy(T& value)
  {
    const std::uint8_t* at = take(1, sizeof(T));
    if (at)
      std::memcpy(&value, at, sizeof(T));
    return at != nullptr;
  }

  const std::uint8_t* mData;
  std::size_t mSize;
  std::size_t mAt = 0;
};

template <typename T>
T entry(const std::uint8_t* at, std::uint64_t index)
{
  T value;
  std::memcpy(&value, at + index * sizeof(T), sizeof(T));
  return value;
}

bool refuse(std::string& problem, const char* reason)
{
  problem = reason;
  return false;
}

bool finiteFloats(const std::uint8_t* at, std::uint64_t count)
{
  for (std::uint64_t i = 0; i < count; ++i)
    if (!std::isfinite(entry<float>(at, i)))
      return false;
  return true;
}

bool indicesBelow(const std::uint8_t* at, std::uint64_t count, std::size_t width, std::uint32_t limit)
{
  for (std::uint64_t i = 0; i < count; ++i)
  {
    const std::uint32_t value = width == 1 ? at[i] : width == 2 ? entry<std::uint16_t>(at, i) : entry<std::uint32_t>(at, i);
    if (value >= limit)
      return false;
  }
  return true;
}

// Whether a little-endian chunk header of the family and chunk comes next, and its version
bool header(Reader& in, const char* family, const char* chunk, std::uint32_t& version, std::string& problem)
{
  const std::uint8_t* mark = in.take(1, 4);
  if (!mark || std::memcmp(mark, family, 3) != 0 || !in.tag(chunk) || !in.dword(version))
  {
    problem = std::string("it has no ") + std::string(chunk, 4) + " header where one belongs";
    return false;
  }
  if ((mark[3] & 1) == 0)
    return refuse(problem, "it was cooked for a big-endian platform");
  return true;
}

// Whether a many-vertex hull's support map names only the hull's vertices
bool supportMapFits(Reader& in, std::uint32_t hullVertices, std::string& problem)
{
  // Per-direction sample vertices, then each vertex's neighbours, whose offsets are rebuilt as 16-bit running totals
  // of the valency counts.
  std::uint32_t version = 0, subdivision = 0, samples = 0;
  if (!header(in, "ICE", "SUPM", version, problem) || !header(in, "ICE", "GAUS", version, problem))
    return false;
  if (!in.dword(subdivision) || !in.dword(samples))
    return refuse(problem, "it ends inside its support map");
  if (subdivision == 0 || subdivision > 0xFFFF || samples > 0xFFFF ||
      std::uint64_t(samples) != 6ull * subdivision * subdivision)
    return refuse(problem, "its support map size does not match its subdivision");
  const std::uint8_t* sampleVertices = in.take(samples, 2);
  if (!sampleVertices)
    return refuse(problem, "it ends inside its support map");
  for (std::uint32_t i = 0; i < samples * 2; ++i)
    if (sampleVertices[i] >= hullVertices)
      return refuse(problem, "its support map names a vertex the hull does not have");

  std::uint32_t valencyVertices = 0, neighbourCount = 0, largestValency = 0;
  if (!header(in, "ICE", "VALE", version, problem))
    return false;
  if (!in.dword(valencyVertices) || !in.dword(neighbourCount) || !in.dword(largestValency))
    return refuse(problem, "it ends inside its vertex valencies");
  if (valencyVertices != hullVertices)
    return refuse(problem, "its vertex valencies do not list each hull vertex");
  if (neighbourCount > 0xFFFF || largestValency > 0xFFFF)
    return refuse(problem, "its vertex valencies exceed the format's 16-bit offsets");
  const std::size_t valencyBytes = largestValency <= 0xFF ? 1 : 2;
  const std::uint8_t* valencies = in.take(valencyVertices, valencyBytes);
  const std::uint8_t* neighbours = valencies ? in.take(neighbourCount, 1) : nullptr;
  if (!neighbours)
    return refuse(problem, "it ends inside its vertex valencies");
  std::uint32_t total = 0;
  for (std::uint32_t i = 0; i < valencyVertices; ++i)
    total += valencyBytes == 1 ? valencies[i] : entry<std::uint16_t>(valencies, i);
  if (total != neighbourCount)
    return refuse(problem, "its vertex valencies do not add up to its neighbour list");
  for (std::uint32_t i = 0; i < neighbourCount; ++i)
    if (neighbours[i] >= hullVertices)
      return refuse(problem, "its neighbour list names a vertex the hull does not have");
  return true;
}

// Whether a cooked convex hull's counts and indices fit its data
bool convexFits(Reader& in, std::string& problem)
{
  std::uint32_t version = 0, flags = 0, hullVersion = 0;
  if (!header(in, "NXS", "CVXM", version, problem))
    return false;
  if (version != kConvexVersion)
    return refuse(problem, "its convex mesh format is not the one PhysX 3.4 cooks");
  if (!in.dword(flags))
    return refuse(problem, "it ends inside its convex mesh header");
  if (!header(in, "ICE", "CLHL", hullVersion, problem) || !header(in, "ICE", "CVHL", hullVersion, problem))
    return false;

  std::uint32_t vertices = 0, edgeWord = 0, polygons = 0, vertexRefs = 0;
  if (!in.dword(vertices) || !in.dword(edgeWord) || !in.dword(polygons) || !in.dword(vertexRefs))
    return refuse(problem, "it ends inside its hull counts");
  // The format holds the vertex and polygon counts in bytes and the edge count in 15 bits.
  if (vertices == 0 || vertices > 0xFF || polygons == 0 || polygons > 0xFF || edgeWord > 0xFFFF)
    return refuse(problem, "its hull counts are outside what the format holds");
  const std::uint32_t edges = edgeWord & ~kEdgeListFlag;
  const bool edgeList = (edgeWord & kEdgeListFlag) != 0;

  const std::uint8_t* hullVertices = in.take(vertices, 12);
  if (!hullVertices || (hullVersion <= 6 && !in.skip(1, 2)))
    return refuse(problem, "it ends inside its hull vertices");
  if (!finiteFloats(hullVertices, std::uint64_t(vertices) * 3))
    return refuse(problem, "its hull vertices are not finite");
  const std::uint8_t* polygonData = in.take(polygons, kPolygonBytes);
  if (!polygonData)
    return refuse(problem, "it ends inside its polygons");
  const std::uint8_t* refs = in.take(vertexRefs, 1);
  if (!refs)
    return refuse(problem, "it ends inside its polygon vertex references");
  const std::uint8_t* edgeFaces = in.take(edges, 2);
  if (!edgeFaces)
    return refuse(problem, "it ends inside its edge faces");

  for (std::uint32_t i = 0; i < polygons; ++i)
  {
    const std::uint8_t* polygon = polygonData + std::size_t(i) * kPolygonBytes;
    const std::uint32_t firstRef = entry<std::uint16_t>(polygon + 16, 0);
    const std::uint32_t refCount = polygon[18];
    if (!finiteFloats(polygon, 4))
      return refuse(problem, "its polygon planes are not finite");
    if (refCount < 3 || firstRef + refCount > vertexRefs)
      return refuse(problem, "a polygon reaches past the hull's vertex references");
    if (polygon[19] >= vertices)
      return refuse(problem, "a polygon names a vertex the hull does not have");
  }
  if (!indicesBelow(refs, vertexRefs, 1, vertices))
    return refuse(problem, "its polygons name a vertex the hull does not have");
  if (!indicesBelow(edgeFaces, std::uint64_t(edges) * 2, 1, polygons))
    return refuse(problem, "its edges name a polygon the hull does not have");
  if (hullVersion > 5)
  {
    const std::uint8_t* vertexFaces = in.take(vertices, 3);
    if (!vertexFaces)
      return refuse(problem, "it ends inside its vertex faces");
    // The loader writes the no-polygon mark itself for hulls cooked before these were stored, so it is allowed here.
    for (std::uint32_t i = 0; i < vertices * 3; ++i)
      if (vertexFaces[i] != kNoPolygon && vertexFaces[i] >= polygons)
        return refuse(problem, "its vertices name a polygon the hull does not have");
  }
  if (edgeList && hullVersion > 7)
  {
    const std::uint8_t* edgeVertices = in.take(std::uint64_t(edges) * 2, 2);
    if (!edgeVertices)
      return refuse(problem, "it ends inside its edge list");
    if (!indicesBelow(edgeVertices, std::uint64_t(edges) * 2, 2, vertices))
      return refuse(problem, "its edge list names a vertex the hull does not have");
  }

  float mass = 0.0f, supportMap = 0.0f;
  if (!in.skip(7, 4) || !in.real(mass) || (mass != -1.0f && !in.skip(12, 4)))
    return refuse(problem, "it ends inside its bounds and mass properties");
  if (!in.real(supportMap))
    return refuse(problem, "it ends before its support map flag");
  if (supportMap == 1.0f)
  {
    if (!supportMapFits(in, vertices, problem))
      return false;
  }
  else if (supportMap != -1.0f)
  {
    return refuse(problem, "its support map flag is neither set nor clear");
  }
  if (!in.skip(4, 4))
    return refuse(problem, "it ends inside its internal extents");
  return true;
}

// Whether an RTree's pages name only its triangles and pages, within the queries' 128-entry stack
bool rtreeFits(Reader& in, std::uint32_t triangles, std::string& problem)
{
  // Pages hold six rows of four bounds, then four node words. A word with its low bit set is a leaf naming 1 to 16
  // triangles, otherwise the byte offset of a child page.
  std::uint32_t version = 0, pageSize = 0, roots = 0, levels = 0, nodes = 0, pages = 0, unused = 0;
  if (!in.tag("RTRE") || !in.dword(version))
    return refuse(problem, "it has no RTRE header where one belongs");
  if (version != kTreeVersion)
    return refuse(problem, "its RTree format is not the one PhysX 3.4 cooks");
  if (!in.skip(16, 4) || !in.dword(pageSize) || !in.dword(roots) || !in.dword(levels) || !in.dword(nodes) ||
      !in.dword(pages) || !in.dword(unused))
    return refuse(problem, "it ends inside its RTree header");
  const std::uint8_t* pageData = in.take(pages, kRTreePageBytes);
  if (!pageData)
    return refuse(problem, "it ends inside its RTree pages");
  if (pageSize != kRTreePageNodes || roots == 0 || roots > pages || roots > kRTreeStack)
    return refuse(problem, "its RTree root pages do not fit its pages");

  const auto occupied = [](const std::uint8_t* page, std::uint32_t node)
  {
    return !(entry<float>(page, node) > entry<float>(page, 3 * kRTreePageNodes + node));
  };
  std::vector<std::uint8_t> reached(pages, 0);
  // Each page with the largest stack size the queries can have when they reach it.
  std::vector<std::pair<std::uint32_t, std::uint32_t>> pending;
  for (std::uint32_t page = 0; page < roots; ++page)
    pending.emplace_back(page, roots);
  while (!pending.empty())
  {
    const auto [page, depth] = pending.back();
    pending.pop_back();
    if (reached[page])
      return refuse(problem, "its RTree reaches a page twice");
    reached[page] = 1;
    const std::uint8_t* at = pageData + std::size_t(page) * kRTreePageBytes;
    std::uint32_t used = 0;
    for (std::uint32_t node = 0; node < kRTreePageNodes; ++node)
      used += occupied(at, node) ? 1 : 0;
    const std::uint32_t peak = depth - 1 + used;
    if (peak > kRTreeStack)
      return refuse(problem, "its RTree is deeper than the SDK's query stack");
    for (std::uint32_t node = 0; node < kRTreePageNodes; ++node)
    {
      if (!occupied(at, node))
        continue;
      const std::uint32_t word = entry<std::uint32_t>(at, 6 * kRTreePageNodes + node);
      if (word & 1)
      {
        const std::uint64_t first = word >> 5, count = ((word >> 1) & 15) + 1;
        if (first + count > triangles)
          return refuse(problem, "its RTree names a triangle the mesh does not have");
      }
      else
      {
        if (word % kRTreePageBytes != 0 || word / kRTreePageBytes >= pages)
          return refuse(problem, "its RTree points outside its pages");
        pending.emplace_back(word / kRTreePageBytes, peak);
      }
    }
  }
  return true;
}

// Whether a BV4 tree's blocks name only its triangles and blocks, within the queries' 256-entry stack
bool bv4Fits(Reader& in, std::uint32_t triangles, std::string& problem)
{
  // Blocks hold four 16-byte nodes, three rows of quantized bounds then four child words. A child word with its low
  // bit set is a leaf naming 1 to 15 triangles, otherwise its high bits are a child block's node offset and bits 1-2
  // its child count less two. With no nodes, queries test every triangle.
  std::uint32_t version = 0, root = 0, nodes = 0;
  if (!in.tag("BV4 ") || !in.dword(version))
    return refuse(problem, "it has no BV4 header where one belongs");
  if (version != kTreeVersion)
    return refuse(problem, "its BV4 tree format is not the one PhysX 3.4 cooks");
  if (!in.skip(4, 4) || !in.dword(root) || !in.skip(6, 4) || !in.dword(nodes))
    return refuse(problem, "it ends inside its BV4 header");
  const std::uint8_t* nodeData = in.take(nodes, kBV4NodeBytes);
  if (!nodeData)
    return refuse(problem, "it ends inside its BV4 nodes");
  if (nodes == 0)
    return true;
  if (nodes % kBV4BlockNodes != 0)
    return refuse(problem, "its BV4 nodes do not fill whole blocks");
  if (root & 1)
    return refuse(problem, "its BV4 root does not name a block of nodes");

  std::vector<std::uint8_t> reached(nodes / kBV4BlockNodes, 0);
  // Each block's word with the largest stack size the queries can have when they reach it.
  std::vector<std::pair<std::uint32_t, std::uint32_t>> pending{{root, 1}};
  while (!pending.empty())
  {
    const auto [word, depth] = pending.back();
    pending.pop_back();
    const std::uint32_t offset = word >> kBV4OffsetShift;
    if (offset % kBV4BlockNodes != 0 || offset >= nodes)
      return refuse(problem, "its BV4 tree points outside its nodes");
    if (reached[offset / kBV4BlockNodes])
      return refuse(problem, "its BV4 tree reaches a block twice");
    reached[offset / kBV4BlockNodes] = 1;
    const std::uint32_t children = std::min<std::uint32_t>(2 + ((word >> 1) & 3), kBV4BlockNodes);
    const std::uint8_t* childWords = nodeData + std::size_t(offset) * kBV4NodeBytes + kBV4ChildWordsAt;
    std::uint32_t internal = 0;
    for (std::uint32_t child = 0; child < children; ++child)
      internal += (entry<std::uint32_t>(childWords, child) & 1) ? 0 : 1;
    const std::uint32_t peak = depth - 1 + internal;
    if (peak > kBV4Stack)
      return refuse(problem, "its BV4 tree is deeper than the SDK's query stack");
    for (std::uint32_t child = 0; child < children; ++child)
    {
      const std::uint32_t childWord = entry<std::uint32_t>(childWords, child);
      if (childWord & 1)
      {
        const std::uint32_t primitive = childWord >> 1;
        const std::uint64_t first = primitive >> 4, count = primitive & 15;
        if (count == 0 || first + count > triangles)
          return refuse(problem, "its BV4 tree names a triangle the mesh does not have");
      }
      else
      {
        pending.emplace_back(childWord, peak);
      }
    }
  }
  return true;
}

// Whether the GPU midphase's packed nodes fit the fixed arrays of 32 they are read into
bool bv32Fits(Reader& in, std::string& problem)
{
  std::uint32_t version = 0, root = 0, packed = 0;
  if (!in.tag("BV32") || !in.dword(version))
    return refuse(problem, "it has no BV32 header where one belongs");
  if (version != kTreeVersion)
    return refuse(problem, "its BV32 tree format is not the one PhysX 3.4 cooks");
  if (!in.skip(4, 4) || !in.dword(root) || !in.dword(packed))
    return refuse(problem, "it ends inside its BV32 header");
  for (std::uint32_t i = 0; i < packed; ++i)
  {
    std::uint32_t count = 0;
    if (!in.dword(count))
      return refuse(problem, "it ends inside its BV32 nodes");
    if (count == 0 || count > kBV32NodeLimit)
      return refuse(problem, "a BV32 node holds more children than the format allows");
    if (!in.skip(std::uint64_t(count) * 9, 4))
      return refuse(problem, "it ends inside its BV32 nodes");
  }
  return true;
}

// Whether a cooked triangle mesh's counts, tables and flags fit its data
bool triangleMeshFits(Reader& in, std::string& problem)
{
  std::uint32_t version = 0, midphase = kMidphaseRTree, flags = 0, vertices = 0, triangles = 0;
  if (!header(in, "NXS", "MESH", version, problem))
    return false;
  if (version < kOldestMeshVersion || version > kMeshVersion)
    return refuse(problem, "its triangle mesh format is not one PhysX 3.4 reads");
  if ((version >= 14 && !in.dword(midphase)) || !in.dword(flags) || (version <= 12 && !in.skip(1, 4)) ||
      !in.dword(vertices) || !in.dword(triangles))
    return refuse(problem, "it ends inside its triangle mesh header");
  if (midphase != kMidphaseRTree && midphase != kMidphaseBV4)
    return refuse(problem, "its midphase structure is not one PhysX 3.4 knows");
  if ((flags & ~kMeshFlags) != 0 || ((flags & kIndices8) && (flags & kIndices16)))
    return refuse(problem, "its triangle mesh flags are not ones PhysX 3.4 writes");
  if (vertices < 3 || triangles == 0)
    return refuse(problem, "it holds no triangles");

  const std::size_t indexBytes = (flags & kIndices8) ? 1 : (flags & kIndices16) ? 2 : 4;
  const std::uint64_t indexCount = std::uint64_t(triangles) * 3;
  const std::uint8_t* points = in.take(vertices, 12);
  if (!points)
    return refuse(problem, "it ends inside its vertices");
  if (!finiteFloats(points, std::uint64_t(vertices) * 3))
    return refuse(problem, "its vertices are not finite");
  const std::uint8_t* indices = in.take(indexCount, indexBytes);
  if (!indices)
    return refuse(problem, "it ends inside its triangles");
  if (!indicesBelow(indices, indexCount, indexBytes, vertices))
    return refuse(problem, "a triangle names a vertex the mesh does not have");
  if ((flags & kMaterialIndices) && !in.skip(triangles, 2))
    return refuse(problem, "it ends inside its triangle materials");
  if (flags & kFaceRemap)
  {
    std::uint32_t largest = 0;
    if (!in.dword(largest) || !in.skip(triangles, largest <= 0xFF ? 1 : largest <= 0xFFFF ? 2 : 4))
      return refuse(problem, "it ends inside its face remap");
  }
  if ((flags & kAdjacencies) && !in.skip(indexCount, 4))
    return refuse(problem, "it ends inside its triangle adjacencies");
  if (!(midphase == kMidphaseRTree ? rtreeFits(in, triangles, problem) : bv4Fits(in, triangles, problem)))
    return false;

  std::uint32_t triangleFlags = 0;
  if (!in.skip(7, 4) || !in.dword(triangleFlags))
    return refuse(problem, "it ends inside its bounds");
  if (triangleFlags != 0 && triangleFlags != triangles)
    return refuse(problem, "its per-triangle flags do not match its triangles");
  if (!in.skip(triangleFlags, 1))
    return refuse(problem, "it ends inside its per-triangle flags");

  if (flags & kGpuData)
  {
    std::uint32_t adjacentVertices = 0;
    if (version < 15 && !in.dword(adjacentVertices))
      return refuse(problem, "it ends inside its GPU data");
    const std::uint8_t* gpuIndices = in.take(indexCount, indexBytes);
    if (!gpuIndices || !in.skip(std::uint64_t(triangles) * 4, 4) ||
        (version < 15 && !in.skip(std::uint64_t(vertices) * 2 + adjacentVertices, 4)) || !in.skip(triangles, 4))
      return refuse(problem, "it ends inside its GPU data");
    if (!indicesBelow(gpuIndices, indexCount, indexBytes, vertices))
      return refuse(problem, "a GPU triangle names a vertex the mesh does not have");
    if (!bv32Fits(in, problem))
      return false;
  }
  return true;
}

// Whether a height field's stored samples, limits and column count agree with its rows and columns
bool heightFieldFits(Reader& in, std::string& problem)
{
  std::uint32_t version = 0, rows = 0, columns = 0, format = 0, stride = 0, samples = 0;
  float rowLimit = 0.0f, columnLimit = 0.0f, columnCount = 0.0f;
  if (!header(in, "NXS", "HFHF", version, problem))
    return false;
  if (!in.dword(rows) || !in.dword(columns) || !in.real(rowLimit) || !in.real(columnLimit) ||
      !in.real(columnCount) || !in.skip(2, 4) || !in.skip(1, 2) || !in.dword(format) || !in.skip(6, 4) ||
      !in.dword(stride) || !in.dword(samples) || !in.skip(2, 4))
    return refuse(problem, "it ends inside its heightfield header");
  if (rows < 2 || columns < 2)
    return refuse(problem, "it has fewer than two rows or columns");
  if (std::uint64_t(rows) * columns != samples)
    return refuse(problem, "its sample count does not match its rows and columns");
  if (rowLimit != float(rows - 2) || columnLimit != float(columns - 2) || columnCount != float(columns))
    return refuse(problem, "its row and column limits do not match its rows and columns");
  if (format != kHeightFieldS16 || stride != kHeightFieldSampleBytes)
    return refuse(problem, "its samples are not in the 16-bit format PhysX 3.4 reads");
  if (!in.skip(samples, kHeightFieldSampleBytes))
    return refuse(problem, "it ends inside its samples");
  return true;
}
} // namespace

bool cookedShapeFits(const std::string& type, const std::uint8_t* data, std::size_t size, std::string& problem)
{
  if (size > kSizeLimit)
    return refuse(problem, "it exceeds the bridge size limit");
  Reader in(data, size);
  if (type == "CONVEX")
    return convexFits(in, problem);
  if (type == "TRIANGLE")
    return triangleMeshFits(in, problem);
  if (type == "HEIGHTFIELD")
    return heightFieldFits(in, problem);
  return refuse(problem, "it is not cooked convex, triangle or heightfield data");
}
} // namespace pxbridge_detail
