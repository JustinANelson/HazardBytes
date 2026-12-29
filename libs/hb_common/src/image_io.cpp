#include "hb/image_io.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <fstream>
#include <vector>

namespace hb {
namespace {

void stbi_write_callback(void* context, void* data, int size) {
    auto* out = static_cast<std::ofstream*>(context);
    if (out != nullptr && data != nullptr && size > 0) {
        out->write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
}

} // namespace

bool write_rgba_png(const std::filesystem::path& path,
                    int width,
                    int height,
                    const std::uint8_t* rgba_pixels) {
    if (width <= 0 || height <= 0 || rgba_pixels == nullptr) {
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    const int ok = stbi_write_png_to_func(stbi_write_callback, &out, width, height, 4, rgba_pixels, width * 4);
    out.flush();
    return ok != 0 && static_cast<bool>(out);
}

bool write_bgra_png(const std::filesystem::path& path,
                    int width,
                    int height,
                    const std::uint8_t* bgra_pixels) {
    if (width <= 0 || height <= 0 || bgra_pixels == nullptr) {
        return false;
    }
    const std::size_t pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    std::vector<std::uint8_t> rgba(pixels * 4u);
    for (std::size_t i = 0; i < pixels; ++i) {
        const std::size_t o = i * 4u;
        rgba[o + 0] = bgra_pixels[o + 2]; // R
        rgba[o + 1] = bgra_pixels[o + 1]; // G
        rgba[o + 2] = bgra_pixels[o + 0]; // B
        rgba[o + 3] = 255;                // Opaque PNG
    }
    return write_rgba_png(path, width, height, rgba.data());
}

} // namespace hb
