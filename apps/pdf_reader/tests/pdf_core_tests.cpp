#include "hb/pdf/document.hpp"
#include "hb/pdf/links.hpp"
#include "hb/pdf/render_queue.hpp"
#include "hb/pdf/view.hpp"

#include "fpdf_edit.h"
#include "fpdf_save.h"
#include "fpdfview.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL [" << __LINE__ << "]: " #cond << '\n';                    \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int run_annotation_tests(const std::filesystem::path& src_pdf, const std::filesystem::path& tmp);

namespace {

struct TestWriter : public FPDF_FILEWRITE {
    std::ofstream* stream = nullptr;
};

int write_cb(FPDF_FILEWRITE* pThis, const void* pData, unsigned long size) {
    auto* w = static_cast<TestWriter*>(pThis);
    w->stream->write(static_cast<const char*>(pData), static_cast<std::streamsize>(size));
    return static_cast<bool>(*w->stream) ? 1 : 0;
}

std::vector<FPDF_WCHAR> ascii_to_utf16(const char* s) {
    std::vector<FPDF_WCHAR> out;
    while (*s != '\0') {
        out.push_back(static_cast<FPDF_WCHAR>(*s++));
    }
    out.push_back(0);
    return out;
}

bool create_sample_pdf(const std::filesystem::path& path) {
    FPDF_InitLibrary();
    FPDF_DOCUMENT doc = FPDF_CreateNewDocument();
    if (doc == nullptr) {
        FPDF_DestroyLibrary();
        return false;
    }

    auto add_page_content = [&](int idx, const char* sheet_title, const char* subtitle, bool draw_plan) {
        FPDF_PAGE p = FPDFPage_New(doc, idx, 612.0, 792.0);
        auto add_text = [&](const char* str, float x, float y, float sz, unsigned r, unsigned g, unsigned b) {
            FPDF_PAGEOBJECT t = FPDFPageObj_NewTextObj(doc, "Helvetica", sz);
            auto w = ascii_to_utf16(str);
            FPDFText_SetText(t, w.data());
            FPDFPageObj_SetFillColor(t, r, g, b, 255);
            FPDFPageObj_Transform(t, 1.0, 0.0, 0.0, 1.0, x, y);
            FPDFPage_InsertObject(p, t);
        };
        auto add_rect = [&](float x, float y, float w, float h, float sw, unsigned r, unsigned g, unsigned b) {
            FPDF_PAGEOBJECT obj = FPDFPageObj_CreateNewRect(x, y, w, h);
            FPDFPageObj_SetStrokeColor(obj, r, g, b, 255);
            FPDFPageObj_SetStrokeWidth(obj, sw);
            FPDFPath_SetDrawMode(obj, FPDF_FILLMODE_NONE, 1);
            FPDFPage_InsertObject(p, obj);
        };

        // Drawing border & title block
        add_rect(24, 24, 564, 744, 2.0f, 30, 41, 59);
        add_rect(24, 24, 564, 66, 1.2f, 30, 41, 59);
        add_text(sheet_title, 40, 62, 18.0f, 15, 23, 42);
        add_text(subtitle, 40, 40, 11.0f, 71, 85, 105);
        add_text("HAZARD BYTES CONSTRUCTION DEMO - NOT FOR PERMIT", 330, 40, 9.0f, 100, 116, 139);

        if (draw_plan) {
            // Simple architectural floor plan outline
            add_rect(60, 420, 220, 280, 2.5f, 15, 23, 42);
            add_rect(60, 560, 120, 140, 1.5f, 15, 23, 42);
            add_text("GRID A - MECHANICAL ROOM", 76, 635, 11.0f, 30, 41, 59);
            add_text("OFFICE 102 (24'-0\" x 18'-0\")", 76, 495, 11.0f, 30, 41, 59);
            add_text("SLAB: 4\" CONC. W/ 6x6 WWM", 76, 470, 9.5f, 71, 85, 105);
            add_text("REF: FOOTING DETAIL F1", 76, 445, 10.0f, 185, 28, 28);

            // Detail F1 callout in lower-left (source for Copy Section demo)
            add_rect(65, 130, 190, 120, 2.0f, 30, 64, 175);
            add_rect(95, 150, 130, 32, 2.0f, 15, 23, 42);
            add_rect(142, 182, 36, 52, 2.0f, 15, 23, 42);
            add_text("DETAIL F1 - FOOTING", 78, 234, 11.0f, 30, 64, 175);
            add_text("3000 PSI  24\"x12\" MIN", 84, 138, 9.5f, 51, 65, 85);
            add_text("SCALE: 1\" = 1'-0\"", 330, 720, 11.0f, 71, 85, 105);
            add_text("PASTE AREA / OVERLAY TEST ZONE", 325, 640, 10.0f, 100, 116, 139);
        } else {
            add_text("FOOTING SCHEDULE - CONTINUOUS & SPREAD", 60, 660, 13.0f, 15, 23, 42);
            add_text("F1: 24\" W x 12\" D - (3) #5 CONT.", 60, 620, 11.0f, 51, 65, 85);
            add_text("F2: 36\" W x 16\" D - (4) #5 CONT.", 60, 595, 11.0f, 51, 65, 85);
        }

        FPDFPage_GenerateContent(p);
        FPDF_ClosePage(p);
    };

    add_page_content(0, "Foundation Detail A1.01", "SHEET A1.01 - PLAN & FOOTING CALLOUT", true);
    add_page_content(1, "Panel Schedule E3.01", "SHEET S2.01 - FOUNDATION DETAILS", false);

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    TestWriter w{};
    w.version = 1;
    w.WriteBlock = write_cb;
    w.stream = &out;
    const FPDF_BOOL ok = FPDF_SaveAsCopy(doc, &w, 0);
    out.flush();
    FPDF_CloseDocument(doc);
    FPDF_DestroyLibrary();
    return ok != 0 && static_cast<bool>(out);
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--emit-sample") {
        return create_sample_pdf(argv[2]) ? 0 : 1;
    }

    const auto tmp = std::filesystem::temp_directory_path() / "hb_pdf_core_test_dir";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp, ec);
    CHECK(!ec);

    const auto src_pdf = tmp / "sample_plan.pdf";
    CHECK(create_sample_pdf(src_pdf));

    hb::pdf::PdfDocument doc;
    std::string err;
    CHECK(doc.open(src_pdf, &err));
    CHECK(doc.is_open());
    CHECK(doc.page_count() == 2);

    float pw = 0, ph = 0;
    CHECK(doc.page_size_pts(0, pw, ph));
    CHECK(pw > 600.0f && ph > 700.0f);

    // Render page 0
    const auto bmp = doc.render_page(0, 1.0f, 0);
    CHECK(!bmp.empty());
    CHECK(bmp.width > 500 && bmp.height > 700);

    // Search text across both pages
    const auto m1 = doc.search_text("Foundation");
    CHECK(!m1.empty());
    CHECK(m1[0].page_index == 0);
    CHECK(!m1[0].boxes.empty());

    const std::string extracted_txt = doc.extract_text_in_rect(0, hb::pdf::PdfRect{30.0f, 55.0f, 320.0f, 85.0f});
    CHECK(extracted_txt.find("Foundation") != std::string::npos);

    const auto m2 = doc.search_text("E3.01");
    CHECK(!m2.empty());
    CHECK(m2[0].page_index == 1);

    // High-DPI snapshot copy region
    const auto crop = doc.copy_region(0, hb::pdf::PdfRect{60.0f, 660.0f, 320.0f, 740.0f}, 2.0f);
    CHECK(!crop.empty());
    CHECK(crop.width > 400 && crop.height > 100);

    // Save copy with all construction markup types including pasted section
    std::vector<hb::pdf::MarkupItem> markups;
    {
        hb::pdf::MarkupItem paste{};
        paste.id = 1;
        paste.page_index = 1; // paste section from page 1 onto page 2!
        paste.kind = hb::pdf::MarkupKind::StampPaste;
        paste.rect = hb::pdf::PdfRect{100.0f, 400.0f, 360.0f, 480.0f};
        paste.stamp_bitmap = crop;
        markups.push_back(std::move(paste));

        hb::pdf::MarkupItem txt{};
        txt.id = 2;
        txt.page_index = 1;
        txt.kind = hb::pdf::MarkupKind::TextBox;
        txt.rect = hb::pdf::PdfRect{100.0f, 340.0f, 300.0f, 370.0f};
        txt.font_size = 14.0f;
        txt.color_rgba = 0xE11D48FFu;
        txt.text = "Verify footing depth per RFI-04";
        markups.push_back(std::move(txt));

        hb::pdf::MarkupItem note{};
        note.id = 3;
        note.page_index = 0;
        note.kind = hb::pdf::MarkupKind::CommentNote;
        note.rect = hb::pdf::PdfRect{350.0f, 650.0f, 370.0f, 670.0f};
        note.text = "Field checked OK";
        markups.push_back(std::move(note));

        hb::pdf::MarkupItem box{};
        box.id = 4;
        box.page_index = 0;
        box.kind = hb::pdf::MarkupKind::BoxRect;
        box.rect = hb::pdf::PdfRect{60.0f, 680.0f, 300.0f, 730.0f};
        box.stroke_width = 2.0f;
        markups.push_back(std::move(box));

        hb::pdf::MarkupItem arrow{};
        arrow.id = 5;
        arrow.page_index = 0;
        arrow.kind = hb::pdf::MarkupKind::Arrow;
        arrow.rect = hb::pdf::PdfRect{340.0f, 640.0f, 280.0f, 690.0f};
        markups.push_back(std::move(arrow));

        hb::pdf::MarkupItem ink{};
        ink.id = 6;
        ink.page_index = 0;
        ink.kind = hb::pdf::MarkupKind::Freehand;
        ink.points = {{100.0f, 200.0f}, {140.0f, 220.0f}, {180.0f, 210.0f}};
        markups.push_back(std::move(ink));

        hb::pdf::MarkupItem cloud{};
        cloud.id = 7;
        cloud.page_index = 0;
        cloud.kind = hb::pdf::MarkupKind::RevisionCloud;
        cloud.rect = hb::pdf::PdfRect{300.0f, 280.0f, 470.0f, 360.0f};
        cloud.color_rgba = 0xE11D48FFu;
        cloud.stroke_width = 2.0f;
        markups.push_back(std::move(cloud));

        hb::pdf::MarkupItem meas{};
        meas.id = 8;
        meas.page_index = 0;
        meas.kind = hb::pdf::MarkupKind::MeasureLine;
        meas.rect = hb::pdf::PdfRect{60.0f, 405.0f, 280.0f, 405.0f};
        meas.color_rgba = 0x2563EBFFu;
        meas.stroke_width = 1.5f;
        meas.font_size = 11.0f;
        meas.text = hb::pdf::format_measurement(220.0f, 18.0f, false);
        markups.push_back(std::move(meas));
    }

    const auto out_pdf = tmp / "sample_marked.pdf";
    CHECK(doc.save_copy(out_pdf, markups, &err));

    const auto out_png = tmp / "sheet1.png";
    CHECK(doc.export_page_png(0, 1.0f, 0, markups, out_png, &err));
    CHECK(std::filesystem::exists(out_png, ec));
    CHECK(std::filesystem::file_size(out_png, ec) > 1000);

    hb::pdf::PdfDocument reopened;
    CHECK(reopened.open(out_pdf, &err));
    CHECK(reopened.page_count() == 2);
    CHECK(!reopened.render_page(1, 1.0f).empty());

    // Geometry, measurement formatting, visual diff, extract & merge tests
    const auto cloud_pts = hb::pdf::generate_revision_cloud_points(hb::pdf::PdfRect{0, 0, 120, 80}, 10.0f);
    CHECK(cloud_pts.size() >= 16);
    CHECK(hb::pdf::format_measurement(18.0f * 24.0f, 18.0f, false) == "24'-0\"");
    CHECK(hb::pdf::format_measurement(100.0f, 10.0f, true) == "10.00 m");

    {
        hb::pdf::PageBitmap a{4, 4, std::vector<std::uint8_t>(4 * 4 * 4, 255)};
        hb::pdf::PageBitmap b{4, 4, std::vector<std::uint8_t>(4 * 4 * 4, 255)};
        // Pixel (0,0) dark only in A -> red; pixel (1,0) dark only in B -> blue
        a.bgra[0] = 0; a.bgra[1] = 0; a.bgra[2] = 0;
        b.bgra[4] = 0; b.bgra[5] = 0; b.bgra[6] = 0;
        const auto diff = hb::pdf::compute_visual_diff(a, b);
        CHECK(diff.width == 4 && diff.height == 4);
        CHECK(diff.bgra[2] > 180 && diff.bgra[0] < 80); // Red
        CHECK(diff.bgra[4] > 180 && diff.bgra[6] < 80); // Blue
    }

    const auto extracted_pdf = tmp / "extracted_p2.pdf";
    CHECK(doc.extract_pages("2", extracted_pdf, &err));
    hb::pdf::PdfDocument ext_doc;
    CHECK(ext_doc.open(extracted_pdf, &err));
    CHECK(ext_doc.page_count() == 1);
    CHECK(!ext_doc.search_text("E3.01").empty());
    ext_doc.close();

    const auto merged_pdf = tmp / "merged_4p.pdf";
    CHECK(doc.merge_with_pdf(src_pdf, merged_pdf, &err));
    hb::pdf::PdfDocument merge_doc;
    CHECK(merge_doc.open(merged_pdf, &err));
    CHECK(merge_doc.page_count() == 4);
    merge_doc.close();

    // Custom bookmarks sidecar round-trip
    std::vector<hb::pdf::BookmarkItem> bms = {
        {"A1.01 Foundation", 0, 0, true},
        {"E3.01 Panel Schedule", 1, 0, true},
    };
    CHECK(hb::pdf::save_custom_bookmarks(src_pdf, bms));
    const auto loaded_bms = hb::pdf::load_custom_bookmarks(src_pdf);
    CHECK(loaded_bms.size() == 2);
    CHECK(loaded_bms[0].title == "A1.01 Foundation");
    CHECK(loaded_bms[1].page_index == 1);

    // Area/Perimeter polygon takeoff & Count pins + CSV/Markdown markup export
    {
        const std::vector<std::pair<float, float>> sq = {{0, 0}, {180, 0}, {180, 180}, {0, 180}}; // 10ft x 10ft @ 18 pts/ft
        const auto [area_pts2, perim_pts] = hb::pdf::compute_polygon_area_perimeter_pts(sq);
        CHECK(std::fabs(area_pts2 - 32400.0f) < 1.0f);
        CHECK(std::fabs(perim_pts - 720.0f) < 1.0f);
        CHECK(hb::pdf::format_area_perimeter(area_pts2, perim_pts, 18.0f, false) == "100.0 sq ft (P: 40.0 ft)");
        CHECK(hb::pdf::format_area_perimeter(10000.0f, 400.0f, 10.0f, true) == "100.00 m2 (P: 40.00 m)");

        hb::pdf::MarkupItem area_m{};
        area_m.id = 9;
        area_m.page_index = 0;
        area_m.kind = hb::pdf::MarkupKind::AreaPolygon;
        area_m.points = sq;
        area_m.text = hb::pdf::format_area_perimeter(area_pts2, perim_pts, 18.0f, false);
        markups.push_back(area_m);

        hb::pdf::MarkupItem pin{};
        pin.id = 10;
        pin.page_index = 0;
        pin.kind = hb::pdf::MarkupKind::CountPin;
        pin.rect = hb::pdf::PdfRect{100, 100, 120, 120};
        pin.text = "1";
        pin.group = "VAV, L3";
        markups.push_back(pin);

        const auto csv_out = tmp / "markups.csv";
        const auto md_out = tmp / "markups.md";
        CHECK(hb::pdf::export_markups_csv(markups, csv_out, bms));
        CHECK(hb::pdf::export_markups_markdown(markups, "sample.pdf", md_out));
        CHECK(std::filesystem::file_size(csv_out, ec) > 40);
        CHECK(std::filesystem::file_size(md_out, ec) > 40);
        {
            std::ifstream in(csv_out);
            std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            CHECK(body.find("Sheet") != std::string::npos);
            CHECK(body.find("A1.01 Foundation") != std::string::npos);
            CHECK(body.find("SUMMARY,CountPins,1") != std::string::npos);
            CHECK(body.find("SUMMARY,\"Count: VAV, L3\",1") != std::string::npos);
        }
        CHECK(!doc.has_changed_on_disk());

        // Flattened Submittal PDF export
        const auto flat_pdf = tmp / "sample_flattened.pdf";
        CHECK(doc.save_copy(flat_pdf, markups, &err, true));
        hb::pdf::PdfDocument flat_doc;
        CHECK(flat_doc.open(flat_pdf, &err));
        CHECK(flat_doc.page_count() == 2);
        CHECK(!flat_doc.render_page(0, 1.0f).empty());
        flat_doc.close();

        // Shift-ortho 45-degree snap + Callout markup check
        const auto [sx, sy] = hb::pdf::snap_point_ortho(0.0f, 0.0f, 100.0f, 10.0f);
        CHECK(std::fabs(sy) < 0.01f && std::fabs(sx - 100.498f) < 0.1f);
        const auto [dx, dy] = hb::pdf::snap_point_ortho(0.0f, 0.0f, 50.0f, 48.0f);
        CHECK(std::fabs(dx - dy) < 0.01f);
        CHECK(std::string(hb::pdf::markup_kind_name(hb::pdf::MarkupKind::Callout)) == "Callout");
    }

    // Searching text that was read earlier
    {
        const auto page_text = doc.read_page_text(0);
        CHECK(page_text.text.size() > 10 && page_text.text.size() == page_text.boxes.size());
        CHECK(hb::pdf::find_in_page_text(page_text, 0, "foundation", false, 9).size() ==
              hb::pdf::find_in_page_text(page_text, 0, "FOUNDATION", false, 9).size());
        CHECK(doc.read_page_text(99).text.empty());

        hb::pdf::PageText t;
        auto add = [&](std::u16string_view s, int x, int y) { // 10 x 10 pt characters
            for (const char16_t c : s) {
                t.text.push_back(c);
                if (c == u' ') t.boxes.push_back({});
                else t.boxes.push_back({static_cast<std::int16_t>(x * 4), static_cast<std::int16_t>(y * 4),
                                        static_cast<std::int16_t>(x * 4 + 40), static_cast<std::int16_t>(y * 4 + 40)});
                x += 10;
            }
        };
        add(u"HVAC PIPING ", 100, 500);
        add(u"PLAN 2\" CHWS", 100, 480);
        const auto two_lines = hb::pdf::find_in_page_text(t, 4, "piping  plan", false, 9);
        CHECK(two_lines.size() == 1 && two_lines[0].page_index == 4 && two_lines[0].boxes.size() == 2);
        CHECK(std::fabs(two_lines[0].boxes[0].left - 150) < 0.1f && std::fabs(two_lines[0].boxes[0].right - 210) < 0.1f);
        CHECK(std::fabs(two_lines[0].boxes[1].left - 100) < 0.1f && std::fabs(two_lines[0].boxes[1].top - 490) < 0.1f);
        CHECK(hb::pdf::find_in_page_text(t, 0, "2\xE2\x80\x9D chws", false, 9).size() == 1); // curly quote
        CHECK(hb::pdf::find_in_page_text(t, 0, "piping", true, 9).empty());
        CHECK(hb::pdf::find_in_page_text(t, 0, "P", true, 2).size() == 2);
        CHECK(hb::pdf::find_in_page_text(t, 0, "  ", false, 9).empty());
    }

    // Exporting the view
    {
        using namespace hb::pdf;
        auto difference = [](const PageBitmap& a, const PageBitmap& b) {
            if (a.empty() || a.width != b.width || a.height != b.height) return 255.0;
            double sum = 0;
            for (std::size_t i = 0; i < a.bgra.size(); ++i) sum += std::abs(int(a.bgra[i]) - int(b.bgra[i]));
            return sum / static_cast<double>(a.bgra.size());
        };
        float pw = 0, ph = 0;
        CHECK(doc.page_size_pts(0, pw, ph));
        const auto view_pdf = tmp / "view.pdf";
        for (int rot = 0; rot < 4; ++rot) {
            const PdfRect region{50, 100, 350, 300};
            const std::vector<ViewPart> view{{&doc, nullptr, 0, region, rot}};
            CHECK(export_view_pdf(view, view_pdf));
            PdfDocument saved;
            CHECK(saved.open(view_pdf) && saved.page_count() == 1);
            float w = 0, h = 0;
            CHECK(saved.page_size_pts(0, w, h));
            const bool sideways = rot % 2 == 1;
            CHECK(std::fabs(w - (sideways ? 200 : 300)) < 0.5f && std::fabs(h - (sideways ? 300 : 200)) < 0.5f);
            // The same piece of the rotated sheet, in pixels from its top left corner.
            const float dx[] = {50, 100, pw - 350, ph - 300}, dy[] = {ph - 300, 50, 100, pw - 350};
            const auto expected = doc.render_region(0, 2.0f, rot, static_cast<int>(dx[rot] * 2), static_cast<int>(dy[rot] * 2),
                                                    static_cast<int>(w * 2 + 0.5f), static_cast<int>(h * 2 + 0.5f));
            const auto blank = PageBitmap{expected.width, expected.height, std::vector<std::uint8_t>(expected.bgra.size(), 255)};
            const double off = difference(saved.render_page(0, 2.0f), expected), ink = difference(blank, expected);
            CHECK(ink > 0.5 && off < ink * 0.2);
            CHECK(difference(render_view(view, 2.0f), expected) < ink * 0.2);
        }
        // Markups are part of the view, and two sheets fit next to each other.
        MarkupItem box{};
        box.kind = MarkupKind::BoxRect;
        box.rect = PdfRect{100, 150, 200, 250};
        box.color_rgba = 0xFF0000FFu;
        box.stroke_width = 4.0f;
        const std::vector<MarkupItem> marks{box};
        const PdfRect left{50, 100, 350, 300};
        const auto pair = render_view({{&doc, &marks, 0, left, 0}, {&doc, nullptr, 0, left, 0}}, 1.0f);
        CHECK(pair.width == 600 && pair.height == 200);
        auto red_at = [&](int x, int y) {
            const auto* px = &pair.bgra[static_cast<std::size_t>(y * pair.width + x) * 4];
            return px[2] > 200 && px[1] < 80 && px[0] < 80;
        };
        CHECK(red_at(100, 50) && !red_at(400, 50));
        CHECK(pair.bgra[(100u * 600u + 300u) * 4u] < 200); // the line between them
        // A smaller part next to a larger one doesn't change the size of either.
        const auto uneven = render_view({{&doc, &marks, 0, left, 0}, {&doc, nullptr, 0, PdfRect{50, 100, 150, 200}, 0}}, 1.0f);
        CHECK(uneven.width == 600 && uneven.height == 200);
        const auto* corner = &uneven.bgra[(50u * 600u + 100u) * 4u];
        CHECK(corner[2] > 200 && corner[1] < 80);
        CHECK(!export_view_pdf({}, view_pdf) && render_view({{&doc, nullptr, 0, PdfRect{}, 0}}, 1.0f).empty());
    }

    // Pasted sections keep their thin lines when shown small
    {
        hb::pdf::PageBitmap big{};
        big.width = 340;
        big.height = 100;
        big.bgra.assign(340u * 100u * 4u, 255);
        for (std::size_t y = 0; y < 100; ++y) {
            for (std::size_t c = 0; c < 3; ++c) big.bgra[(y * 340u + 171u) * 4u + c] = 0;
        }
        const auto small = hb::pdf::shrink_drawing(big, 100, 30);
        CHECK(small.width == 100 && small.height == 30);
        int dark = 0, white = 0;
        for (std::size_t x = 0; x < 100; ++x) {
            const int v = small.bgra[(15u * 100u + x) * 4u];
            dark += v < 110;
            white += v == 255;
        }
        CHECK(dark == 1 && white == 99);
        CHECK(small.bgra[3] == 255);
        CHECK(hb::pdf::shrink_drawing(big, 340, 100).empty() && hb::pdf::shrink_drawing(big, 400, 90).empty());
    }

    // Background drawing
    {
        using namespace hb::pdf;
        std::atomic<int> finished{0};
        RenderQueue queue([&] { ++finished; });
        auto wait_for = [&](int n) {
            for (int i = 0; i < 500 && finished < n; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return finished >= n;
        };
        const RenderJob whole{&doc, 0, 0, 1.0f}, part{&doc, 0, 1, 2.0f, 10, 20, 120, 80};
        queue.request(RenderSlot::Page, whole);
        CHECK(wait_for(1));
        queue.request(RenderSlot::Page, whole); // already done and waiting to be collected
        queue.request(RenderSlot::Sharp, part);
        CHECK(wait_for(2));
        const auto done = queue.take();
        CHECK(done.size() == 2 && queue.take().empty());
        CHECK(done[0].job == whole && done[0].bitmap.bgra == doc.render_page(0, 1.0f).bgra);
        CHECK(done[1].slot == RenderSlot::Sharp && done[1].bitmap.width == 120 && done[1].bitmap.height == 80);
        for (int i = 1; i <= 50; ++i) queue.request(RenderSlot::Page, {&doc, 0, 0, 1.0f + 0.01f * static_cast<float>(i)});
        bool latest = false;
        for (int i = 0; i < 500 && !latest; ++i) {
            for (const auto& d : queue.take()) latest |= d.job.zoom == 1.5f;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(latest);
        queue.request(RenderSlot::Page, whole);
        queue.reset();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(queue.take().empty());
        queue.request(RenderSlot::Page, whole);
        queue.stop();
    }

    // Sheet references
    {
        using namespace hb::pdf;
        CHECK(sheet_number_in("M3.02 - HVAC PIPING PLAN - LEVEL 1") == "M3.02");
        CHECK(sheet_number_in("A-101: FLOOR PLAN") == "A-101");
        CHECK(sheet_number_in("FP1.01A FIRE PROTECTION") == "FP1.01A");
        CHECK(sheet_number_in("LEVEL 2 PLAN").empty() && sheet_number_in("12").empty() && sheet_number_in("A1").empty());

        PageText t;
        auto add = [&](std::u16string_view s, int x, int y, int size) {
            for (const char16_t ch : s) {
                t.text.push_back(ch);
                if (ch == u' ') t.boxes.push_back({});
                else t.boxes.push_back({static_cast<std::int16_t>(x * 4), static_cast<std::int16_t>(y * 4),
                                        static_cast<std::int16_t>((x + size / 2) * 4), static_cast<std::int16_t>((y + size) * 4)});
                x += size / 2;
            }
            t.text.push_back(u' ');
            t.boxes.push_back({});
        };
        SheetIndex sheets;
        sheets.add("M3.02", 0);
        sheets.add("M5.01", 1);
        sheets.add("M5.02", 2);
        sheets.add("M-701", 3);
        sheets.add("M5.01", 9);
        CHECK(sheets.find("m5.01") == 1 && sheets.find("M701") == 3 && sheets.find("M9.99") == -1);

        add(u"SEE 3/M5.01, M701.", 100, 500, 10);    // detail written in line; dash left out
        add(u"M3.02", 100, 450, 10);                 // this sheet itself
        add(u"M5.01-M5.02", 100, 400, 10);           // two sheets
        add(u"CM5.01 M5.011 AM5.01B", 100, 350, 10); // other things that contain a sheet number
        add(u"12", 307, 315, 10);                    // bubble
        add(u"M5.02", 300, 300, 10);
        const auto links = find_sheet_links(t, 0, sheets);
        CHECK(links.size() == 5);
        CHECK(links[0].target_page == 1 && links[0].detail == "3" && std::fabs(links[0].box.left - 120) < 0.1f);
        CHECK(links[1].target_page == 3 && links[1].detail.empty());
        CHECK(links[2].target_page == 1 && links[3].target_page == 2 && links[3].box.left > links[2].box.right);
        CHECK(links[4].target_page == 2 && links[4].detail == "12" && links[4].box.top > 324.0f);

        t = {};
        add(u"3", 100, 100, 20);
        add(u"PUMP DETAIL", 130, 110, 12);
        add(u"SCALE: N.T.S.", 130, 98, 8);
        add(u"3", 500, 600, 20); // a note, not a title
        add(u"4", 900, 100, 20);
        add(u"NTS", 930, 98, 8);
        add(u"4", 1200, 100, 20);
        add(u"NTS", 1230, 98, 8);
        PdfRect where;
        CHECK(find_detail_title(t, "3", where) && std::fabs(where.left - 100) < 0.1f);
        CHECK(!find_detail_title(t, "4", where)); // two places fit
        CHECK(!find_detail_title(t, "7", where));

        t = {};
        add(u"M5.01", 1000, 40, 12);
        add(u"M3.02", 3300, 60, 40);
        add(u"M5.02", 3200, 200, 10);
        CHECK(title_block_number(t, 3456, 2592) == "M3.02");
        add(u"M9.01", 3300, 120, 40);
        CHECK(title_block_number(t, 3456, 2592).empty()); // no clear winner

        // Links stored in a file, and page labels
        const auto linked = tmp / "linked.pdf";
        {
            std::ofstream f(linked, std::ios::binary);
            f << "%PDF-1.4\n"
                 "1 0 obj <</Type/Catalog/Pages 2 0 R/PageLabels<</Nums[0<</P(M1.01)>>1<</P(M2.01)>>]>>>> endobj\n"
                 "2 0 obj <</Type/Pages/Count 2/Kids[3 0 R 4 0 R]>> endobj\n"
                 "3 0 obj <</Type/Page/Parent 2 0 R/MediaBox[0 0 600 400]/Annots["
                 "<</Type/Annot/Subtype/Link/Rect[10 20 60 40]/Dest[4 0 R/XYZ 100 300 0]>>"
                 "<</Type/Annot/Subtype/Link/Rect[70 20 90 40]/A<</S/GoTo/D[4 0 R/Fit]>>>>"
                 "<</Type/Annot/Subtype/Link/Rect[100 20 120 40]/A<</S/URI/URI(https://example.com)>>>>]>> endobj\n"
                 "4 0 obj <</Type/Page/Parent 2 0 R/MediaBox[0 0 600 400]>> endobj\n"
                 "trailer <</Size 5/Root 1 0 R>>\n%%EOF\n";
        }
        PdfDocument with_links;
        CHECK(with_links.open(linked));
        const auto stored = with_links.read_links(0);
        CHECK(stored.size() == 2 && stored[0].target_page == 1 && stored[1].target_page == 1);
        CHECK(stored[0].has_spot && std::fabs(stored[0].spot_x - 100) < 0.1f && std::fabs(stored[0].spot_y - 300) < 0.1f);
        CHECK(!stored[1].has_spot && std::fabs(stored[1].box.left - 70) < 0.1f);
        CHECK(with_links.read_links(1).empty() && with_links.read_links(9).empty());
        CHECK(with_links.page_label(1) == "M2.01" && with_links.page_label(7).empty());
    }

    // Zoom and fit
    {
        using namespace hb::pdf;
        const auto fp = fit_page(2592, 1728, 1000, 600); // 36x24 in sheet
        CHECK(std::fabs(1728 * fp.zoom - (600 - 2 * kFitMargin)) < 0.1f && 2592 * fp.zoom < 1000);
        CHECK(std::fabs(fp.pan_x * 2 + 2592 * fp.zoom - 1000) < 0.1f); // centred
        const auto fw = fit_width(2592, 1728, 1000, 600);
        CHECK(std::fabs(2592 * fw.zoom - (1000 - 2 * kFitMargin)) < 0.1f && fw.pan_y >= kFitMargin);
        const auto za = zoom_about(fp, fp.zoom * 3, 700, 200);
        CHECK(std::fabs((700 - za.pan_x) / za.zoom - (700 - fp.pan_x) / fp.zoom) < 0.1f); // same point under cursor
        CHECK(std::fabs((200 - za.pan_y) / za.zoom - (200 - fp.pan_y) / fp.zoom) < 0.1f);
        const auto ar = zoom_to_area(fp, 400, 350, 300, 300, 1000, 600); // dragged up and left
        CHECK(std::fabs(ar.zoom - fp.zoom * 10) < 0.01f);
        CHECK(std::fabs((500 - ar.pan_x) / ar.zoom - (350 - fp.pan_x) / fp.zoom) < 0.1f); // its middle is centred
        CHECK(std::fabs((300 - ar.pan_y) / ar.zoom - (325 - fp.pan_y) / fp.zoom) < 0.1f);
        CHECK(zoom_about(fp, 1e6f, 0, 0).zoom == kMaxZoom && zoom_about(fp, 0.0f, 0, 0).zoom == kMinZoom);
        const auto lost = keep_visible(ViewState{1.0f, -99999, 99999}, 612, 792, 1000, 600);
        CHECK(lost.pan_x + 612 > 0 && lost.pan_y < 600);

        // Leaving the corner of a big sheet for a small page must not lose the page.
        const auto on = settle_on_page(ViewState{1.0f, -1500, -1100}, 612, 792, 1000, 600);
        CHECK(std::fabs(on.pan_x - 194) < 0.1f && std::fabs(on.pan_y - (600 - 792 - kFitMargin)) < 0.1f);

        // Scrolling reaches the edge first, then asks for the next page.
        ViewState sv = fit_page(612, 792, 1000, 600);
        CHECK(scroll_page(sv, 90, 792, 600) == 1 && scroll_page(sv, -90, 792, 600) == -1); // whole page showing
        sv = fit_width(612, 792, 1000, 600);
        CHECK(scroll_page(sv, -90, 792, 600) == -1); // already at the top
        int notches = 0;
        while (scroll_page(sv, 90, 792, 600) == 0 && notches < 100) ++notches;
        CHECK(notches > 5 && notches < 20);
        CHECK(std::fabs(sv.pan_y + 792 * sv.zoom - (600 - kFitMargin)) < 0.1f); // bottom edge showing
        CHECK(std::fabs(landing_pan_y(sv.zoom, -1, 792, 600) - sv.pan_y) < 0.1f);
        CHECK(landing_pan_y(sv.zoom, 1, 792, 600) == kFitMargin);
        CHECK(scroll_page(sv, -90, 792, 600) == 0);

        // Part of a page lands exactly where the whole page has it, at every rotation. PDFium smooths a few
        // edge pixels differently, so the match must be close, and far better than one pixel off.
        for (int rot = 0; rot < 4; ++rot) {
            constexpr int kX = 100, kY = 150, kSize = 1000;
            const auto whole = doc.render_page(0, 2.0f, rot);
            const auto part = doc.render_region(0, 2.0f, rot, kX, kY, kSize, kSize);
            CHECK(part.width == kSize && part.height == kSize);
            CHECK(whole.width > kX + kSize && whole.height > kY + kSize);
            auto difference = [&](int dx, int dy) {
                double sum = 0.0;
                for (int y = 0; y < kSize; ++y) {
                    for (int x = 0; x < kSize * 4; ++x) {
                        const int a = part.bgra[static_cast<std::size_t>(y) * kSize * 4 + x];
                        const int b = whole.bgra[static_cast<std::size_t>(y + kY + dy) * whole.width * 4 + (kX + dx) * 4 + x];
                        sum += std::abs(a - b);
                    }
                }
                return sum / (4.0 * kSize * kSize);
            };
            const double here = difference(0, 0);
            CHECK(here < 0.05);
            for (const auto& [dx, dy] : {std::pair{-1, 0}, {1, 0}, {0, -1}, {0, 1}}) {
                CHECK(difference(dx, dy) > 0.1 && difference(dx, dy) > here * 20.0);
            }
        }
        CHECK(doc.render_region(0, 0.0f, 0, 0, 0, 10, 10).empty());
        CHECK(doc.render_region(99, 1.0f, 0, 0, 0, 10, 10).empty());

        // The app draws the next page in the background while the current one is in use.
        const auto expected = doc.render_page(1, 1.0f);
        bool same = true;
        std::thread worker([&] {
            for (int i = 0; i < 40; ++i) same = same && doc.render_page(1, 1.0f).bgra == expected.bgra;
        });
        for (int i = 0; i < 40; ++i) {
            (void)doc.render_region(0, 3.0f, 0, i, i, 200, 200);
            (void)doc.search_text("FOOTING");
        }
        worker.join();
        CHECK(same);
    }

    if (const int rc = run_annotation_tests(src_pdf, tmp); rc != 0) return rc;
    if (argc >= 3 && std::string(argv[1]) == "--keep-annotated") {
        std::filesystem::copy_file(tmp / "annots.pdf", argv[2], std::filesystem::copy_options::overwrite_existing, ec);
    }

    doc.close();
    reopened.close();
    std::filesystem::remove_all(tmp, ec);

    std::cout << "All hb_pdf_tests passed.\n";
    return 0;
}
