#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace hybrid_core {

// Writes tightly packed RGBA8 pixels (row-major, top-left origin) to a PNG file.
bool writePngRgba8(const std::string &path,
                   uint32_t width,
                   uint32_t height,
                   const uint8_t *rgba8,
                   std::string &errorOut);

// Reads a PNG file and decodes it to tightly packed RGBA8 pixels (row-major, top-left origin).
bool readPngRgba8(const std::string &path,
                  uint32_t &widthOut,
                  uint32_t &heightOut,
                  std::vector<uint8_t> &rgba8Out,
                  std::string &errorOut);

} // namespace hybrid_core
