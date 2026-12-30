#include "hb/pdf/document.hpp"

#include "fpdf_edit.h"
#include "fpdf_save.h"
#include "fpdfview.h"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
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
