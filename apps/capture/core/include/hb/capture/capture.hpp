#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace hb::capture {

struct CaptureImage {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba; // top-down tightly packed width * height * 4

    bool empty() const noexcept { return width <= 0 || height <= 0 || rgba.empty(); }
};

enum class AnnotKind : int {
    Arrow = 0,
    Box = 1,
    Highlight = 2,
    StepPin = 3,
    Text = 4,
    Pixelate = 5,
    Blur = 6,
};

struct Annotation {
    std::uint32_t id = 0;
    AnnotKind kind = AnnotKind::Arrow;
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    std::uint32_t color_rgba = 0xE11D48FFu; // RRGGBBAA
    float stroke_width = 3.0f;
    int step_num = 1;
    std::string text;
};

CaptureImage capture_virtual_screen();
CaptureImage crop_image(const CaptureImage& src, int x, int y, int w, int h);

bool copy_image_to_clipboard(const CaptureImage& img);
bool read_image_from_clipboard(CaptureImage& out_img);

void move_annotations(std::vector<Annotation>& annots, float dx, float dy); // e.g. after a crop
CaptureImage flatten_annotations(const CaptureImage& base, const std::vector<Annotation>& annots);
bool save_capture_png(const CaptureImage& base,
                      const std::vector<Annotation>& annots,
                      const std::filesystem::path& out_path);

} // namespace hb::capture
