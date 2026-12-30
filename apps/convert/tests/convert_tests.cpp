#include "hb/convert/converter.hpp"
#include "hb/image_io.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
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

    // Naming templates, recursive folder expansion & field stamp
    CHECK(hb::convert::format_output_stem("{name}_{w}x{h}_{seq}", "site", 1920, 1080, 7) == "site_1920x1080_007");
    const auto expanded = hb::convert::expand_image_paths({tmp});
    CHECK(expanded.size() >= 3);

    hb::convert::ConvertOptions stamp_opts{};
    stamp_opts.format = hb::convert::OutputFormat::Png;
    stamp_opts.max_dimension = 0;
    stamp_opts.add_field_stamp = true;
    stamp_opts.stamp_text = "TEST 2026-12-29";
    stamp_opts.name_template = "{name}_stamped";
    const auto sr = hb::convert::convert_image(src, tmp / "out_stamp", stamp_opts);
    CHECK(sr.ok && sr.dst.stem().string() == "input_stamped");

    // Estimate converted preview + Image-to-PDF combine
    std::uint64_t eb = 0, ea = 0;
    int ew = 0, eh = 0, tw = 0, th = 0;
    std::vector<std::uint8_t> trgba;
    CHECK(hb::convert::estimate_converted_image(src, jpg_opts, 128, eb, ea, ew, eh, tw, th, trgba));
    CHECK(eb > 0 && ea > 0 && ew == 200 && eh == 150 && !trgba.empty());

    const auto pdf_out = tmp / "combined.pdf";
    CHECK(hb::convert::combine_images_to_pdf({src, sr.dst}, jpg_opts, pdf_out));
    CHECK(std::filesystem::file_size(pdf_out, ec) > 200);
    {
        std::ifstream pin(pdf_out, std::ios::binary);
        std::string pbody((std::istreambuf_iterator<char>(pin)), std::istreambuf_iterator<char>());
        CHECK(pbody.rfind("%PDF-1.4", 0) == 0);
        CHECK(pbody.find("%%EOF") != std::string::npos);
    }

    // FastStone Tier 1 tests: resize modes, search-replace rename + {date}, rename_only, subfolders, conflicts, rotate/grayscale
    {
        hb::convert::ConvertOptions dim_opts{};
        int dw = 0, dh = 0;
        dim_opts.resize_mode = hb::convert::ResizeMode::Percentage;
        dim_opts.scale_percent = 50;
        hb::convert::compute_target_dimensions(400, 300, dim_opts, dw, dh);
        CHECK(dw == 200 && dh == 150);

        dim_opts.resize_mode = hb::convert::ResizeMode::FitBox;
        dim_opts.box_width = 200; dim_opts.box_height = 100;
        hb::convert::compute_target_dimensions(400, 300, dim_opts, dw, dh);
        CHECK(dw == 133 && dh == 100);

        dim_opts.resize_mode = hb::convert::ResizeMode::ExactStretch;
        dim_opts.no_upscale = false;
        hb::convert::compute_target_dimensions(400, 300, dim_opts, dw, dh);
        CHECK(dw == 200 && dh == 100);

        dim_opts.resize_mode = hb::convert::ResizeMode::LongestEdge;
        dim_opts.max_dimension = 1920; dim_opts.no_upscale = true;
        hb::convert::compute_target_dimensions(400, 300, dim_opts, dw, dh);
        CHECK(dw == 400 && dh == 300);

        hb::convert::ConvertOptions rn_opts{};
        rn_opts.name_template = "{date}_{name}_{seq}";
        rn_opts.rename_find = "IMG_";
        rn_opts.rename_replace = "AHU01_";
        const std::string rn_stem = hb::convert::format_output_stem_ex(rn_opts, "IMG_04", 0, 0, 10);
        CHECK(rn_stem.find("AHU01_04_010") != std::string::npos);

        // Nested subfolder preservation + rename-only + conflict Skip / AutoRename
        const auto nest_in = tmp / "site" / "MechRoom";
        std::filesystem::create_directories(nest_in, ec);
        const auto nest_src = nest_in / "IMG_unit.png";
        CHECK(hb::write_rgba_png(nest_src, 80, 60, rgba.data()));

        hb::convert::ConvertOptions ro{};
        ro.rename_only = true;
        ro.name_template = "{name}";
        ro.rename_find = "IMG_";
        ro.rename_replace = "RTU_";
        ro.base_input_root = tmp / "site";
        ro.preserve_subfolders = true;
        const auto r1 = hb::convert::convert_image(nest_src, tmp / "site_out", ro);
        CHECK(r1.ok && !r1.skipped);
        CHECK(r1.dst == (tmp / "site_out" / "MechRoom" / "RTU_unit.png"));
        CHECK(r1.bytes_after == r1.bytes_before);

        ro.conflict_action = hb::convert::ConflictAction::Skip;
        const auto r_skip = hb::convert::convert_image(nest_src, tmp / "site_out", ro);
        CHECK(r_skip.ok && r_skip.skipped);

        ro.conflict_action = hb::convert::ConflictAction::AutoRename;
        const auto r_ren = hb::convert::convert_image(nest_src, tmp / "site_out", ro);
        CHECK(r_ren.ok && !r_ren.skipped && r_ren.dst.filename().string() == "RTU_unit (1).png");

        // Rotate 90 CW + Grayscale
        std::vector<std::uint8_t> px(4 * 3 * 4, 255);
        px[0] = 200; px[1] = 50; px[2] = 10; px[3] = 255;
        int pw = 4, ph = 3;
        hb::convert::ConvertOptions adj{};
        adj.rotate = hb::convert::RotateMode::Cw90;
        adj.grayscale = true;
        hb::convert::apply_pixel_adjustments_rgba(px, pw, ph, adj);
        CHECK(pw == 3 && ph == 4);
        CHECK(px[0] == px[1] && px[1] == px[2]);
    }

    // One batch never replaces its own source pictures or its own results
    {
        const auto dir = tmp / "clash";
        std::filesystem::create_directories(dir / "other", ec);
        const std::vector<std::uint8_t> red(16 * 16 * 4, 200);
        const std::vector<std::filesystem::path> in = {dir / "a.png", dir / "other" / "A.png", dir / "a_hb.png"};
        for (const auto& p : in) CHECK(hb::write_rgba_png(p, 16, 16, red.data()));
        const auto original = std::filesystem::file_size(in[2], ec);
        hb::convert::ConvertOptions o{};
        o.format = hb::convert::OutputFormat::Png;
        o.preserve_subfolders = false;
        o.taken = std::make_shared<hb::convert::OutputNames>();
        for (const auto& p : in) o.taken->claim(p);
        const auto a = hb::convert::convert_image(in[0], dir, o);
        const auto b = hb::convert::convert_image(in[1], dir, o);
        CHECK(a.ok && b.ok);
        CHECK(a.dst.filename() == "a_hb (1).png"); // a_hb.png is itself a source
        CHECK(b.dst.filename() == "A_hb (2).png");
        CHECK(std::filesystem::file_size(in[2], ec) == original);

        // Even alone, with "Overwrite", a picture does not replace its own source
        hb::convert::ConvertOptions same{};
        same.format = hb::convert::OutputFormat::Png;
        same.name_template = "{name}";
        const auto c = hb::convert::convert_image(in[0], {}, same);
        CHECK(c.ok && c.dst.filename() == "a (1).png");

        // A result from an earlier run may be replaced, and no temporary files stay behind
        const auto d = hb::convert::convert_image(in[1], tmp / "out2", {});
        const auto e = hb::convert::convert_image(in[1], tmp / "out2", {});
        CHECK(d.ok && e.ok && d.dst == e.dst);
        for (const auto& f : std::filesystem::recursive_directory_iterator(tmp)) CHECK(f.path().extension() != ".hb-part");

        // Names outside the Windows code page
        const auto uni = dir / L"Pl\u00e4ne \u65e5\u672c.png";
        CHECK(hb::write_rgba_png(uni, 16, 16, red.data()));
        const auto u = hb::convert::convert_image(uni, {}, {});
        CHECK(u.ok && u.dst.filename() == L"Pl\u00e4ne \u65e5\u672c_hb.jpg" && std::filesystem::exists(u.dst, ec));
    }

    // Transparent areas become white, not black, in formats without transparency
    {
        const auto dir = tmp / "round3";
        std::filesystem::create_directories(dir, ec);
        std::vector<std::uint8_t> clear(200 * 100 * 4, 0);
        for (int i = 0; i < 200 * 50; ++i) { clear[i * 4 + 2] = 200; clear[i * 4 + 3] = 255; } // upper half solid blue
        CHECK(hb::write_rgba_png(dir / "logo.png", 200, 100, clear.data()));
        for (const auto f : {hb::convert::OutputFormat::Jpg, hb::convert::OutputFormat::Bmp}) {
            hb::convert::ConvertOptions o{};
            o.format = f;
            o.max_dimension = 100;
            const auto r = hb::convert::convert_image(dir / "logo.png", dir, o);
            int w = 0, h = 0;
            std::vector<std::uint8_t> px;
            CHECK(r.ok && hb::convert::load_image_rgba_thumb(r.dst, 0, w, h, px) && w == 100 && h == 50);
            const auto* low = &px[(45 * 100 + 50) * 4];
            const auto* high = &px[(5 * 100 + 50) * 4];
            CHECK(low[0] > 245 && low[1] > 245 && low[2] > 245);
            CHECK(high[0] < 15 && high[2] > 185);
        }
        // PNG keeps it, and the hidden black does not darken the edge
        hb::convert::ConvertOptions png{};
        png.format = hb::convert::OutputFormat::Png;
        png.max_dimension = 66;
        const auto kept = hb::convert::convert_image(dir / "logo.png", dir, png);
        int w = 0, h = 0;
        std::vector<std::uint8_t> px;
        CHECK(kept.ok && hb::convert::load_image_rgba_thumb(kept.dst, 0, w, h, px) && px.back() == 0);
        for (std::size_t i = 0; i < px.size(); i += 4) CHECK(px[i + 3] == 0 || px[i + 2] >= 198);

        // Thin lines survive shrinking a lot
        std::vector<std::uint8_t> sheet(1200 * 1200 * 4, 255);
        for (int y = 0; y < 1200; ++y) for (int c = 0; c < 3; ++c) sheet[(static_cast<std::size_t>(y) * 1200 + 602) * 4 + c] = 0;
        CHECK(hb::write_rgba_png(dir / "sheet.png", 1200, 1200, sheet.data()));
        png.max_dimension = 150;
        const auto thin = hb::convert::convert_image(dir / "sheet.png", dir, png);
        CHECK(thin.ok && hb::convert::load_image_rgba_thumb(thin.dst, 0, w, h, px) && w == 150);
        int darkest = 255;
        for (int x = 0; x < w; ++x) darkest = std::min<int>(darkest, px[(static_cast<std::size_t>(70) * w + x) * 4]);
        CHECK(darkest < 240);

        // A result too large for the format is refused instead of ending the program
        hb::convert::ConvertOptions huge{};
        huge.resize_mode = hb::convert::ResizeMode::ExactStretch;
        huge.no_upscale = false;
        huge.box_width = huge.box_height = 60000;
        const auto big = hb::convert::convert_image(dir / "logo.png", dir, huge);
        CHECK(!big.ok && big.error.find("too large") != std::string::npos);

        // "Skip" does not drop the second of two pictures with the same name
        const std::vector<std::uint8_t> red(16 * 16 * 4, 200);
        std::filesystem::create_directories(dir / "in", ec);
        CHECK(hb::write_rgba_png(dir / "in" / "p.png", 16, 16, red.data()));
        hb::convert::ConvertOptions bmp{};
        bmp.format = hb::convert::OutputFormat::Bmp;
        bmp.name_template = "{name}";
        CHECK(hb::convert::convert_image(dir / "in" / "p.png", {}, bmp).ok);
        hb::convert::ConvertOptions skip{};
        skip.conflict_action = hb::convert::ConflictAction::Skip;
        for (int run = 0; run < 2; ++run) {
            skip.taken = std::make_shared<hb::convert::OutputNames>();
            skip.taken->claim(dir / "in" / "p.png");
            skip.taken->claim(dir / "in" / "p.bmp");
            const auto one = hb::convert::convert_image(dir / "in" / "p.png", {}, skip);
            const auto two = hb::convert::convert_image(dir / "in" / "p.bmp", {}, skip);
            CHECK(one.ok && two.ok);
            CHECK(one.skipped == (run == 1) && two.skipped == (run == 1)); // the second time both are there already
            if (run == 0) CHECK(two.dst.filename() == "p_hb (1).jpg");
        }
        hb::convert::OutputNames names;
        CHECK(names.claim(dir / L"\u00c9t\u00e9.jpg") && !names.claim(dir / L"\u00e9t\u00c9.JPG"));

        // Characters Windows does not allow in names
        hb::convert::ConvertOptions odd{};
        odd.rename_find = "logo";
        odd.rename_replace = "A/B:1";
        const auto named = hb::convert::convert_image(dir / "logo.png", dir, odd);
        CHECK(named.ok && named.dst.filename() == "A_B_1_hb.jpg" && std::filesystem::exists(named.dst, ec));

        // Pictures missing from a PDF are reported
        { std::ofstream(dir / "bad.jpg", std::ios::binary) << "not a picture"; }
        std::vector<std::filesystem::path> left;
        std::string why;
        CHECK(hb::convert::combine_images_to_pdf({dir / "logo.png", dir / "bad.jpg"}, {}, dir / "all.pdf", &why, &left));
        CHECK(left.size() == 1 && left[0].filename() == "bad.jpg");
    }

    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_convert_tests passed.\n";
    return 0;
}
