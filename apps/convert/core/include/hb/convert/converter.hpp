#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <memory>
#include <string>
#include <vector>

namespace hb::convert {

enum class OutputFormat : int {
    Jpg = 0,
    Png = 1,
    Bmp = 2,
};

enum class ResizeMode : int {
    LongestEdge = 0,
    Percentage = 1,
    FitBox = 2,
    ExactStretch = 3,
};

enum class ConflictAction : int {
    Overwrite = 0,
    AutoRename = 1,
    Skip = 2,
};

enum class RotateMode : int {
    None = 0,
    Cw90 = 1,
    Ccw90 = 2,
    Rot180 = 3,
};

// File names a batch may not write to: its own source pictures and what it has written so far.
class OutputNames {
public:
    bool claim(const std::filesystem::path& p, bool is_result = false); // false if the name is already taken
    bool is_result(const std::filesystem::path& p);

private:
    std::mutex mutex_;
    std::map<std::wstring, bool> names_; // true for results
};

struct ConvertOptions {
    OutputFormat format = OutputFormat::Jpg;
    int jpg_quality = 85;
    int max_dimension = 1920; // 0 = keep original size (LongestEdge mode)
    std::uint64_t target_max_bytes = 0; // 0 = disabled; JPEG binary-search cap
    bool auto_orient = true;
    bool preserve_timestamps = false;
    std::string name_template = "{name}_hb"; // supports {name}, {w}, {h}, {seq}, {date}
    int seq_index = 1;
    bool add_field_stamp = false;
    std::string stamp_text; // empty -> uses source filename + date

    // FastStone-inspired Tier 1 options
    ResizeMode resize_mode = ResizeMode::LongestEdge;
    int scale_percent = 100;
    int box_width = 1920;
    int box_height = 1080;
    bool no_upscale = true;

    std::string rename_find;
    std::string rename_replace;
    int seq_start = 1;
    bool rename_only = false;

    std::filesystem::path base_input_root;
    bool preserve_subfolders = true;
    ConflictAction conflict_action = ConflictAction::Overwrite;
    std::shared_ptr<OutputNames> taken; // shared by one batch, so its pictures never replace each other

    RotateMode rotate = RotateMode::None;
    bool flip_h = false;
    bool flip_v = false;
    bool grayscale = false;
    int brightness = 0; // -50..+50
    int contrast = 0;   // -50..+50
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
    bool skipped = false;
    std::string error;
    bool over_target = false; // could not be made as small as target_max_bytes
};

const char* output_format_ext(OutputFormat fmt);
int read_jpeg_exif_orientation(const std::uint8_t* data, std::size_t size);
std::vector<std::uint8_t> apply_exif_orientation_rgba(const std::uint8_t* src,
                                                      int w,
                                                      int h,
                                                      int orientation,
                                                      int& out_w,
                                                      int& out_h);

std::vector<std::filesystem::path> expand_image_paths(const std::vector<std::filesystem::path>& inputs);
std::string format_output_stem(std::string_view tmpl, std::string_view src_stem, int w, int h, int seq);
std::string format_output_stem_ex(const ConvertOptions& opts, std::string_view src_stem, int w, int h, int seq);
void compute_target_dimensions(int sw, int sh, const ConvertOptions& opts, int& ow, int& oh);
void apply_pixel_adjustments_rgba(std::vector<std::uint8_t>& rgba, int& w, int& h, const ConvertOptions& opts);
std::filesystem::path resolve_output_path(const std::filesystem::path& src,
                                          const std::filesystem::path& out_dir,
                                          const ConvertOptions& opts,
                                          const std::string& out_stem,
                                          const std::string& ext,
                                          bool& out_skip);
void stamp_text_bottom_right_rgba(std::uint8_t* rgba, int w, int h, std::string_view text);

// Decodes image pixels, applies EXIF orientation upright, optionally downscales,
// optionally stamps text, and re-encodes cleanly - stripping ALL EXIF/GPS metadata.
ConvertItemResult convert_image(const std::filesystem::path& src,
                                const std::filesystem::path& out_dir,
                                const ConvertOptions& opts);

// Loads an image file into RGBA bytes for quick GUI preview thumbnails.
bool load_image_rgba_thumb(const std::filesystem::path& path,
                           int max_dim,
                           int& out_w,
                           int& out_h,
                           std::vector<std::uint8_t>& out_rgba);

// Estimates output dimensions/bytes for a queued image and returns a preview thumbnail.
bool estimate_converted_image(const std::filesystem::path& src,
                              const ConvertOptions& opts,
                              int max_thumb_dim,
                              std::uint64_t& out_bytes_before,
                              std::uint64_t& out_bytes_after,
                              int& out_w,
                              int& out_h,
                              int& thumb_w,
                              int& thumb_h,
                              std::vector<std::uint8_t>& thumb_rgba);

// Combines images into a single multi-page PDF 1.4 using DCTDecode JPEG streams (zero external deps).
bool combine_images_to_pdf(const std::vector<std::filesystem::path>& images,
                           const ConvertOptions& opts,
                           const std::filesystem::path& out_pdf,
                           std::string* error_out = nullptr,
                           std::vector<std::filesystem::path>* left_out = nullptr, // could not be read
                           const std::atomic<bool>* cancel = nullptr);

} // namespace hb::convert
