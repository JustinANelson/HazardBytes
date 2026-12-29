#pragma once

#include <cstdint>
#include <filesystem>

namespace hb {

// Writes a tightly packed BGRA buffer (width * height * 4) to a PNG file.
bool write_bgra_png(const std::filesystem::path& path,
                    int width,
                    int height,
                    const std::uint8_t* bgra_pixels);

// Writes a tightly packed RGBA buffer (width * height * 4) to a PNG file.
bool write_rgba_png(const std::filesystem::path& path,
                    int width,
                    int height,
                    const std::uint8_t* rgba_pixels);

} // namespace hb
