#include "hybrid_core/image_io.hpp"

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <cstring>

namespace hybrid_core {

bool writePngRgba8(const std::string &path,
                   uint32_t width,
                   uint32_t height,
                   const uint8_t *rgba8,
                   std::string &errorOut) {
    if (path.empty()) {
        errorOut = "PNG output path is empty.";
        return false;
    }
    if (width == 0 || height == 0 || rgba8 == nullptr) {
        errorOut = "Invalid image dimensions or null pixel buffer.";
        return false;
    }
    const int stride = static_cast<int>(width * 4u);
    const int ok = stbi_write_png(path.c_str(),
                                  static_cast<int>(width),
                                  static_cast<int>(height),
                                  4,
                                  rgba8,
                                  stride);
    if (ok == 0) {
        errorOut = "stbi_write_png failed for path: " + path;
        return false;
    }
    errorOut.clear();
    return true;
}

bool readPngRgba8(const std::string &path,
                  uint32_t &widthOut,
                  uint32_t &heightOut,
                  std::vector<uint8_t> &rgba8Out,
                  std::string &errorOut) {
    if (path.empty()) {
        errorOut = "PNG input path is empty.";
        return false;
    }
    int w = 0, h = 0, comp = 0;
    stbi_uc *pixels = stbi_load(path.c_str(), &w, &h, &comp, 4);
    if (pixels == nullptr || w <= 0 || h <= 0) {
        errorOut = "stbi_load failed for path '" + path + "': " +
                   (stbi_failure_reason() != nullptr ? stbi_failure_reason() : "unknown error");
        if (pixels != nullptr) stbi_image_free(pixels);
        return false;
    }
    widthOut = static_cast<uint32_t>(w);
    heightOut = static_cast<uint32_t>(h);
    const size_t bytes = static_cast<size_t>(widthOut) * static_cast<size_t>(heightOut) * 4u;
    rgba8Out.resize(bytes);
    std::memcpy(rgba8Out.data(), pixels, bytes);
    stbi_image_free(pixels);
    errorOut.clear();
    return true;
}

} // namespace hybrid_core
