#pragma once

#include <cstdint>
#include <string>

namespace hybrid_core {

// Writes tightly packed RGBA8 pixels (row-major, top-left origin) to a PNG file.
bool writePngRgba8(const std::string &path,
                   uint32_t width,
                   uint32_t height,
                   const uint8_t *rgba8,
                   std::string &errorOut);

} // namespace hybrid_core
