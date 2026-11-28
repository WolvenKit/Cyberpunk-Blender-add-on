#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace pxbridge_detail
{
// Whether cooked CONVEX, TRIANGLE or HEIGHTFIELD data is laid out as the PhysX 3.4 loaders read it
bool cookedShapeFits(const std::string& type, const std::uint8_t* data, std::size_t size, std::string& problem);
}
