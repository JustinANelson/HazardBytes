#include "hb/convert/converter.hpp"
#include "hb/image_io.hpp"

#include <filesystem>
#include <iostream>
#include <vector>

#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL [" << __LINE__ << "]: " #c << '\n'; return 1; } } while (0)

static std::vector<std::uint8_t> make_fake_exif_jpeg(bool little_endian, std::uint16_t orientation) {
    std::vector<std::uint8_t> d = {0xFF, 0xD8, 0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0x00, 0x00};
    auto push16 = [&](std::uint16_t v) {
        if (little_endian) { d.push_back(v & 0xFF); d.push_back((v >> 8) & 0xFF); }
        else               { d.push_back((v >> 8) & 0xFF); d.push_back(v & 0xFF); }
    };
    auto push32 = [&](std::uint32_t v) {
        if (little_endian) {
            d.push_back(v & 0xFF); d.push_back((v >> 8) & 0xFF);
            d.push_back((v >> 16) & 0xFF); d.push_back((v >> 24) & 0xFF);
        } else {
            d.push_back((v >> 24) & 0xFF); d.push_back((v >> 16) & 0xFF);
            d.push_back((v >> 8) & 0xFF); d.push_back(v & 0xFF);
        }
    };
    if (little_endian) { d.push_back('I'); d.push_back('I'); }
    else               { d.push_back('M'); d.push_back('M'); }
    push16(0x002A);
    push32(8); // IFD0 offset
    push16(1); // 1 tag
    push16(0x0112); // Orientation
    push16(3); // SHORT
    push32(1); // count
    push16(orientation);
    push16(0);
    push32(0); // next IFD
    d.push_back(0xFF); d.push_back(0xD9);
    return d;
}

int main() {
    // EXIF orientation parsing (both II and MM byte orders)
    const auto exif_le = make_fake_exif_jpeg(true, 6);
    CHECK(hb::convert::read_jpeg_exif_orientation(exif_le.data(), exif_le.size()) == 6);
    const auto exif_be = make_fake_exif_jpeg(false, 8);
    CHECK(hb::convert::read_jpeg_exif_orientation(exif_be.data(), exif_be.size()) == 8);
    CHECK(hb::convert::read_jpeg_exif_orientation(nullptr, 0) == 1);

    // Pixel rotation for orientation 6 (90 CW) and 3 (180)
    std::vector<std::uint8_t> small(2 * 3 * 4, 0);
    small[0] = 255; small[3] = 255; // top-left pixel is red
    int ow = 0, oh = 0;
    const auto rot6 = hb::convert::apply_exif_orientation_rgba(small.data(), 2, 3, 6, ow, oh);
    CHECK(ow == 3 && oh == 2);
    CHECK(rot6[(0 * 3 + 2) * 4 + 0] == 255); // moved to top-right
    const auto rot3 = hb::convert::apply_exif_orientation_rgba(small.data(), 2, 3, 3, ow, oh);
    CHECK(ow == 2 && oh == 3);
    CHECK(rot3[(2 * 2 + 1) * 4 + 0] == 255); // moved to bottom-right

    const auto tmp = std::filesystem::temp_directory_path() / "hb_convert_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp, ec);
    CHECK(!ec);

    const auto src = tmp / "input.png";
    std::vector<std::uint8_t> rgba(400 * 300 * 4, 255);
    for (int y = 0; y < 300; ++y) {
        for (int x = 0; x < 400; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * 400 + x) * 4;
            rgba[i + 0] = static_cast<std::uint8_t>((x * 13 + y * 7) % 256);
            rgba[i + 1] = static_cast<std::uint8_t>((x * 5 + y * 19) % 256);
            rgba[i + 2] = static_cast<std::uint8_t>((x * 29 + y * 3) % 256);
            rgba[i + 3] = 255;
        }
    }
    CHECK(hb::write_rgba_png(src, 400, 300, rgba.data()));

    hb::convert::ConvertOptions jpg_opts{hb::convert::OutputFormat::Jpg, 85, 200};
    const auto jr = hb::convert::convert_image(src, tmp / "out", jpg_opts);
    CHECK(jr.ok);
    CHECK(jr.orig_w == 400 && jr.orig_h == 300);
    CHECK(jr.out_w == 200 && jr.out_h == 150);
    CHECK(jr.bytes_after > 0);
    CHECK(std::filesystem::exists(jr.dst, ec));

    // Target max file size binary search
    hb::convert::ConvertOptions cap_opts{};
    cap_opts.format = hb::convert::OutputFormat::Jpg;
    cap_opts.max_dimension = 0;
    cap_opts.target_max_bytes = 12 * 1024;
    cap_opts.preserve_timestamps = true;
    const auto cr = hb::convert::convert_image(src, tmp / "out_cap", cap_opts);
    CHECK(cr.ok);
    CHECK(cr.bytes_after <= cap_opts.target_max_bytes);
    CHECK(cr.final_jpg_quality >= 15);

    hb::convert::ConvertOptions png_opts{hb::convert::OutputFormat::Png, 85, 200};
    const auto pr = hb::convert::convert_image(src, tmp / "out", png_opts);
    CHECK(pr.ok && pr.out_w == 200 && pr.out_h == 150);

    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_convert_tests passed.\n";
    return 0;
}
