#include "hybrid_core/image_io.hpp"

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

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

} // namespace hybrid_core
