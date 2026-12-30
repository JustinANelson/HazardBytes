#include "hb/capture/capture.hpp"

#include <filesystem>
#include <iostream>

#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL [" << __LINE__ << "]: " #c << '\n'; return 1; } } while (0)

int main() {
    hb::capture::CaptureImage img;
    img.width = 200;
    img.height = 120;
    img.rgba.assign(static_cast<std::size_t>(img.width) * img.height * 4u, 255);
    // Draw a crisp dark/light checkerboard inside (20,20)-(80,80) so Pixelate/Blur visibly alter pixels
    for (int y = 20; y < 80; ++y) {
        for (int x = 20; x < 80; ++x) {
            auto* p = img.rgba.data() + (static_cast<std::size_t>(y) * img.width + x) * 4u;
            const std::uint8_t v = ((x + y) & 1) ? 20 : 230;
            p[0] = v; p[1] = v; p[2] = v; p[3] = 255;
        }
    }

    // 1. Crop
    const auto cropped = hb::capture::crop_image(img, 10, 10, 100, 60);
    CHECK(cropped.width == 100 && cropped.height == 60);

    // 2. Flatten all annotation kinds (Arrow, Box, Highlight, StepPin, Text, Pixelate, Blur)
    std::vector<hb::capture::Annotation> annots = {
        {1, hb::capture::AnnotKind::Pixelate, 20, 20, 80, 80, 0x000000FFu, 3.0f, 1, ""},
        {2, hb::capture::AnnotKind::Blur, 90, 20, 140, 80, 0x000000FFu, 3.0f, 1, ""},
        {3, hb::capture::AnnotKind::Box, 10, 10, 180, 100, 0xE11D48FFu, 3.0f, 1, ""},
        {4, hb::capture::AnnotKind::Arrow, 15, 15, 150, 90, 0xF5A623FFu, 3.0f, 1, ""},
        {5, hb::capture::AnnotKind::Highlight, 100, 10, 170, 50, 0xF5A623FFu, 2.0f, 1, ""},
        {6, hb::capture::AnnotKind::StepPin, 50, 50, 50, 50, 0x2563EBFFu, 3.0f, 1, ""},
        {7, hb::capture::AnnotKind::Text, 110, 75, 110, 75, 0xF5A623FFu, 2.0f, 1, "OK"},
    };
    const auto flat = hb::capture::flatten_annotations(img, annots);
    CHECK(flat.width == img.width && flat.height == img.height);
    CHECK(flat.rgba != img.rgba);

    // Blurred and pixelated areas stay covered after a crop
    {
        const std::vector<hb::capture::Annotation> hide = {{1, hb::capture::AnnotKind::Pixelate, 60, 40, 120, 80, 0xFFu, 2.0f, 1, ""}};
        const auto covered = hb::capture::crop_image(hb::capture::flatten_annotations(img, hide), 60, 40, 60, 40);
        auto moved = hide;
        hb::capture::move_annotations(moved, -60, -40);
        const auto cropped = hb::capture::flatten_annotations(hb::capture::crop_image(img, 60, 40, 60, 40), moved);
        CHECK(!cropped.empty() && cropped.rgba == covered.rgba);
    }

    // 3. Save PNG round-trip
    const auto out_png = std::filesystem::temp_directory_path() / "hb_capture_test.png";
    std::error_code ec;
    std::filesystem::remove(out_png, ec);
    CHECK(hb::capture::save_capture_png(img, annots, out_png));
    CHECK(std::filesystem::exists(out_png, ec) && std::filesystem::file_size(out_png, ec) > 100);
    std::filesystem::remove(out_png, ec);

    std::cout << "All hb_capture_tests passed.\n";
    return 0;
}
