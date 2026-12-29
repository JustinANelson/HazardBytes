#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace hb::convert {

enum class OutputFormat : int {
    Jpg = 0,
    Png = 1,
    Bmp = 2,
};

struct ConvertOptions {
    OutputFormat format = OutputFormat::Jpg;
    int jpg_quality = 85;
    int max_dimension = 1920; // 0 = keep original size
    std::uint64_t target_max_bytes = 0; // 0 = disabled; JPEG binary-search cap
    bool auto_orient = true;
    bool preserve_timestamps = false;
};

struct ConvertItemResult {
    std::filesystem::path src;
    std::filesystem::path dst;
    int orig_w = 0;
    int orig_h = 0;
    int out_w = 0;
    int out_h = 0;
    std::uint64_t bytes_before = 0;
    std::uint64_t bytes_after = 0;
    int exif_orientation = 1;
    int final_jpg_quality = 0;
    bool ok = false;
    std::string error;
};

const char* output_format_ext(OutputFormat fmt);
int read_jpeg_exif_orientation(const std::uint8_t* data, std::size_t size);
std::vector<std::uint8_t> apply_exif_orientation_rgba(const std::uint8_t* src,
                                                      int w,
                                                      int h,
                                                      int orientation,
                                                      int& out_w,
                                                      int& out_h);

// Decodes image pixels, applies EXIF orientation upright, optionally downscales,
// and re-encodes cleanly - stripping ALL EXIF/GPS metadata.
ConvertItemResult convert_image(const std::filesystem::path& src,
                                const std::filesystem::path& out_dir,
                                const ConvertOptions& opts);

} // namespace hb::convert
