#include "hb/view/viewer.hpp"
#include "hb/image_io.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>

#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL [" << __LINE__ << "]: " #c << '\n'; return 1; } } while (0)

int main() {
    const auto tmp = std::filesystem::temp_directory_path() / "hb_view_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp, ec);
    CHECK(!ec);

    std::vector<std::uint8_t> rgba(120 * 80 * 4, 255);
    rgba[0] = 245; rgba[1] = 166; rgba[2] = 35; rgba[3] = 255;

    const auto p1 = tmp / "img1.png";
    const auto p2 = tmp / "img2.png";
    const auto p10 = tmp / "img10.png";
    CHECK(hb::write_rgba_png(p1, 120, 80, rgba.data()));
    CHECK(hb::write_rgba_png(p2, 120, 80, rgba.data()));
    CHECK(hb::write_rgba_png(p10, 120, 80, rgba.data()));

    // 1. Natural case-insensitive sibling listing: img1, img2, img10
    const auto sibs = hb::view::list_sibling_images(p2);
    CHECK(sibs.size() == 3);
    CHECK(sibs[0].filename() == "img1.png");
    CHECK(sibs[1].filename() == "img2.png");
    CHECK(sibs[2].filename() == "img10.png");

    // 2. Load + rotate + flip + save
    auto img = hb::view::load_image_rgba(p1);
    CHECK(!img.empty() && img.info.width == 120 && img.info.height == 80 && img.info.format_name == "PNG");
    hb::view::rotate_image_90(img, true);
    CHECK(img.info.width == 80 && img.info.height == 120);
    hb::view::flip_image(img, true);
    const auto saved = tmp / "rotated.png";
    CHECK(hb::view::save_image_png(img, saved));
    CHECK(std::filesystem::exists(saved, ec));

    // 3. Background prefetcher
    hb::view::ImagePrefetcher pf;
    pf.request(p10);
    hb::view::DecodedImage pref;
    bool got = false;
    for (int i = 0; i < 40; ++i) {
        if (pf.take_if_ready(p10, pref)) { got = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    CHECK(got && !pref.empty() && pref.info.width == 120);

    // Quick browsing: only the last request counts, and nothing gets mixed up
    for (int i = 0; i < 50; ++i) { pf.request(p1); pf.request(p2); pf.request(p10); }
    got = false;
    for (int i = 0; i < 200 && !got; ++i) {
        got = pf.take_if_ready(p10, pref);
        if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(got && pref.info.path == p10);
    pf.request(tmp / "missing.png");
    pf.cancel();
    pf.request(p2); // still works after cancel
    pf.cancel();

    // 4. Pictures wider than a graphics card takes are shrunk for display
    {
        const int w = 20000, h = 3;
        hb::view::DecodedImage big;
        big.info.width = w;
        big.info.height = h;
        big.rgba.assign(static_cast<std::size_t>(w) * h * 4u, 100);
        const auto small = hb::view::shrink_to_side(big, 16384);
        CHECK(small.info.width == 10000 && small.info.height == 1 && small.rgba.size() == 40000u);
        CHECK(small.rgba[0] == 100 && small.rgba.back() == 100);
        CHECK(hb::view::shrink_to_side(big, 20000).empty());
    }

    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_view_tests passed.\n";
    return 0;
}
