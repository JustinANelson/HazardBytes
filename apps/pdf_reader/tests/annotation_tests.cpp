// Markups must save as standard PDF annotations and come back as editable markups.
// Compiled into hb_pdf_tests; called from main() in pdf_core_tests.cpp.

#include "hb/pdf/document.hpp"
#include "hb/pdf/recovery.hpp"

#include "fpdf_annot.h"
#include "fpdf_edit.h"
#include "fpdf_save.h"
#include "fpdf_transformpage.h"
#include "fpdfview.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL annotation_tests [" << __LINE__ << "]: " #cond << '\n';   \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

namespace {

struct FileWriter : public FPDF_FILEWRITE {
    std::ofstream* stream = nullptr;
};

int write_cb(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
    auto* w = static_cast<FileWriter*>(self);
    w->stream->write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(*w->stream) ? 1 : 0;
}

std::string get_string(FPDF_ANNOTATION a, const char* key) {
    std::vector<FPDF_WCHAR> buf(4096, 0);
    FPDFAnnot_GetStringValue(a, key, buf.data(), static_cast<unsigned long>(buf.size() * 2));
    std::string out;
    for (const FPDF_WCHAR c : buf) {
        if (c == 0) break;
        out.push_back(static_cast<char>(c));
    }
    return out;
}

void set_string(FPDF_ANNOTATION a, const char* key, const std::string& value) {
    std::vector<FPDF_WCHAR> w; // Latin-1
    for (const char c : value) w.push_back(static_cast<unsigned char>(c));
    w.push_back(0);
    FPDFAnnot_SetStringValue(a, key, w.data());
}

// Plays the part of another PDF editor: opens the file with plain PDFium, changes page 1, saves it.
bool edit_externally(const std::filesystem::path& in_path, const std::filesystem::path& out_path,
                     const std::function<void(FPDF_PAGE)>& edit) {
    FPDF_DOCUMENT d = FPDF_LoadDocument(in_path.string().c_str(), nullptr);
    if (d == nullptr) return false;
    FPDF_PAGE p = FPDF_LoadPage(d, 0);
    edit(p);
    FPDF_ClosePage(p);
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    FileWriter w{};
    w.version = 1;
    w.WriteBlock = write_cb;
    w.stream = &out;
    const bool ok = FPDF_SaveAsCopy(d, &w, 0) != 0;
    FPDF_CloseDocument(d);
    return ok;
}

int differing_pixels(const hb::pdf::PageBitmap& a, const hb::pdf::PageBitmap& b) {
    if (a.width != b.width || a.height != b.height || a.empty()) return -1;
    int n = 0;
    for (std::size_t i = 0; i + 3 < a.bgra.size(); i += 4) {
        for (std::size_t c = 0; c < 3; ++c) {
            if (std::abs(static_cast<int>(a.bgra[i + c]) - static_cast<int>(b.bgra[i + c])) > 24) {
                ++n;
                break;
            }
        }
    }
    return n;
}

// Annotations of one type on page 1, or -1.
int count_type(const std::filesystem::path& path, FPDF_ANNOTATION_SUBTYPE type) {
    FPDF_DOCUMENT d = FPDF_LoadDocument(path.string().c_str(), nullptr);
    if (d == nullptr) return -1;
    FPDF_PAGE p = FPDF_LoadPage(d, 0);
    int n = 0;
    for (int i = 0; i < FPDFPage_GetAnnotCount(p); ++i) {
        FPDF_ANNOTATION a = FPDFPage_GetAnnot(p, i);
        n += FPDFAnnot_GetSubtype(a) == type ? 1 : 0;
        FPDFPage_CloseAnnot(a);
    }
    FPDF_ClosePage(p);
    FPDF_CloseDocument(d);
    return n;
}

bool close_to(float a, float b, float tol = 0.01f) { return std::fabs(a - b) < tol; }

} // namespace

int run_annotation_tests(const std::filesystem::path& src_pdf, const std::filesystem::path& tmp) {
    using namespace hb::pdf;
    std::string err;
    PdfDocument doc;
    CHECK(doc.open(src_pdf, &err));
    CHECK(doc.saved_markups().empty());
    const auto clean = doc.render_page(0, 1.0f);

    std::vector<MarkupItem> ms;
    ms.reserve(16); // add() returns references
    auto add = [&](MarkupKind k, PdfRect r, const char* text) -> MarkupItem& {
        MarkupItem m{};
        m.kind = k;
        m.rect = r;
        m.text = text;
        m.author = "Tester";
        m.color_rgba = 0x2563EBFFu;
        m.uid = make_markup_uid();
        ms.push_back(std::move(m));
        return ms.back();
    };
    add(MarkupKind::StampPaste, {310, 470, 540, 600}, "Pasted Section").stamp_bitmap =
        doc.copy_region(0, {60, 125, 260, 255}, 2.0f);
    add(MarkupKind::CommentNote, {520, 620, 540, 640}, "Paren ) ( and \\ slash \xE2\x9C\x93 >> endobj");
    add(MarkupKind::TextBox, {330, 400, 500, 440}, "Line one\nLine two");
    add(MarkupKind::Highlight, {76, 630, 230, 648}, "");
    add(MarkupKind::BoxRect, {60, 680, 300, 730}, "");
    add(MarkupKind::Arrow, {340, 640, 280, 690}, "");
    add(MarkupKind::Freehand, {}, "").points = {{100, 200}, {140, 220.5f}, {180, 210}};
    add(MarkupKind::RevisionCloud, {300, 280, 470, 360}, "Rev 2");
    add(MarkupKind::MeasureLine, {60, 405, 280, 405}, "12'-0\"");
    add(MarkupKind::AreaPolygon, {}, "100.0 sq ft").points = {{60, 430}, {220, 430}, {220, 540}, {60, 540}};
    add(MarkupKind::CountPin, {188, 438, 210, 460}, "7").group = "VAV boxes, L3";

    { // Undo steps share a pasted picture instead of copying it.
        const auto step = ms;
        CHECK(!ms[0].stamp_bitmap.empty() && step[0].stamp_bitmap.shares_with(ms[0].stamp_bitmap));
    }
    { // Unsaved work comes back exactly, and a damaged file is refused.
        UnsavedWork work;
        work.source = std::filesystem::path(u8"C:/Sets/Pl\u00e4ne/set.pdf");
        work.page_index = 3;
        work.known_uids = {"a", "b"};
        work.markups = ms;
        const auto file = tmp / "deeper" / "work.hbunsaved";
        CHECK(write_unsaved_work(file, work));
        UnsavedWork back;
        CHECK(read_unsaved_work(file, back));
        CHECK(back.source == work.source && back.page_index == 3 && back.known_uids == work.known_uids);
        CHECK(same_markups(back.markups, ms));
        back.markups[1].text += "x";
        CHECK(!same_markups(back.markups, ms));

        std::vector<char> data;
        {
            std::ifstream in(file, std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(in), {});
        }
        const auto bad = tmp / "bad.hbunsaved";
        const std::size_t step = std::max<std::size_t>(1, data.size() / 200);
        for (std::size_t cut = 0; cut < data.size(); cut += step) { // cut off at any place
            std::ofstream(bad, std::ios::binary).write(data.data(), static_cast<std::streamsize>(cut));
            CHECK(!read_unsaved_work(bad, back));
        }
        for (std::size_t at = 0; at < std::min<std::size_t>(data.size(), 160); ++at) { // must not crash
            auto broken = data;
            broken[at] = static_cast<char>(0xFF);
            std::ofstream(bad, std::ios::binary).write(broken.data(), static_cast<std::streamsize>(broken.size()));
            (void)read_unsaved_work(bad, back);
        }
    }
    { // Only files of copies that are no longer running are offered.
        const auto folder = tmp / "recovery";
        RecoveryFile here(folder);
        UnsavedWork work;
        work.markups = ms;
        CHECK(here.leftovers().empty());
        CHECK(here.write(work) && here.finish() && std::filesystem::exists(here.path()));
        std::filesystem::path left;
        {
            RecoveryFile other(folder);
            CHECK(other.path() != here.path());
            CHECK(other.write(work) && other.finish());
            CHECK(here.leftovers().empty() && other.leftovers().empty());
            left = other.path();
        }
        CHECK(here.leftovers().size() == 1 && here.leftovers()[0] == left);
        here.remove();
        CHECK(!std::filesystem::exists(here.path()));
    }
    { // Merging keeps ours, adds what others added, and does not bring back what we deleted.
        std::vector<MarkupItem> mine = {ms[1]}, disk = {ms[1], ms[2], ms[3]};
        disk[0].text = "changed elsewhere";
        const auto merged = merge_markups(mine, {ms[1].uid, ms[2].uid}, disk);
        CHECK(merged.size() == 2 && merged[0].text == ms[1].text && merged[1].uid == ms[3].uid);
    }
    { // Saving into the copy again and again, then deleting a markup, leaves the right list behind.
        PdfDocument work;
        const auto copy = tmp / "continued.pdf";
        CHECK(work.open(src_pdf, &err));
        CHECK(work.save_copy(copy, {ms[1], ms[2]}, &err));
        work.continue_in(copy);
        CHECK(work.path() == copy && !work.has_changed_on_disk());
        CHECK(work.save_copy(copy, {ms[2], ms[4]}, &err));
        work.continue_in(copy);
        CHECK(!work.has_changed_on_disk());
        PdfDocument again;
        CHECK(again.open(copy, &err) && again.saved_markups().size() == 2);
        CHECK(again.saved_markups()[0].uid == ms[2].uid && again.saved_markups()[1].uid == ms[4].uid);

        // A file that cannot be opened leaves the current one open.
        std::ofstream(tmp / "broken.pdf") << "not a pdf";
        CHECK(!again.open(tmp / "broken.pdf", &err) && !again.open(tmp / "missing.pdf", &err));
        CHECK(again.is_open() && again.path() == copy && !again.render_page(0, 0.5f).empty());
        CHECK(again.open(again.path(), &err) && again.saved_markups().size() == 2); // Reload
    }
    add(MarkupKind::Callout, {300, 200, 380, 250}, "Check this");

    const auto marked = tmp / "annots.pdf";
    CHECK(doc.save_copy(marked, ms, &err));

    // Every markup is a standard annotation of its proper type, not page content.
    {
        const std::map<std::string, FPDF_ANNOTATION_SUBTYPE> expected = {
            {"Paste", FPDF_ANNOT_STAMP}, {"Comment", FPDF_ANNOT_TEXT}, {"Text", FPDF_ANNOT_FREETEXT},
            {"Highlight", FPDF_ANNOT_HIGHLIGHT}, {"Box", FPDF_ANNOT_SQUARE}, {"Arrow", FPDF_ANNOT_LINE},
            {"Ink", FPDF_ANNOT_INK}, {"Cloud", FPDF_ANNOT_POLYGON}, {"Measure", FPDF_ANNOT_LINE},
            {"Area", FPDF_ANNOT_POLYGON}, {"Count", FPDF_ANNOT_CIRCLE}, {"Callout", FPDF_ANNOT_FREETEXT}};
        FPDF_DOCUMENT d = FPDF_LoadDocument(marked.string().c_str(), nullptr);
        CHECK(d != nullptr);
        FPDF_PAGE p = FPDF_LoadPage(d, 0);
        CHECK(FPDFPage_GetAnnotCount(p) == 13); // the comment also has a pop-up window
        for (int i = 0; i < 13; ++i) {
            FPDF_ANNOTATION a = FPDFPage_GetAnnot(p, i);
            if (FPDFAnnot_GetSubtype(a) == FPDF_ANNOT_POPUP) {
                FPDF_ANNOTATION parent = FPDFAnnot_GetLinkedAnnot(a, "Parent");
                CHECK(parent != nullptr && FPDFAnnot_GetSubtype(parent) == FPDF_ANNOT_TEXT);
                FPDF_ANNOTATION back = FPDFAnnot_GetLinkedAnnot(parent, "Popup");
                CHECK(back != nullptr && FPDFPage_GetAnnotIndex(p, back) == i);
                CHECK(!FPDFAnnot_HasKey(a, "HBIdx"));
                FPDFPage_CloseAnnot(back);
                FPDFPage_CloseAnnot(parent);
                FPDFPage_CloseAnnot(a);
                continue;
            }
            const auto it = expected.find(get_string(a, "Subj"));
            CHECK(it != expected.end());
            CHECK(FPDFAnnot_GetSubtype(a) == it->second);
            CHECK(!FPDFAnnot_HasKey(a, "HBIdx"));
            CHECK(get_string(a, "T") == "Tester");
            CHECK(it->second == FPDF_ANNOT_TEXT || FPDFAnnot_HasKey(a, "AP"));
            FPDFPage_CloseAnnot(a);
        }
        FPDF_ClosePage(p);
        FPDF_CloseDocument(d);
    }

    // They come back equal and editable, and are lifted out of the rendered page.
    PdfDocument re;
    CHECK(re.open(marked, &err));
    const auto& got = re.saved_markups();
    CHECK(got.size() == ms.size());
    for (std::size_t i = 0; i < ms.size(); ++i) {
        const auto& a = ms[i];
        const auto& b = got[i];
        CHECK(a.kind == b.kind);
        CHECK(a.uid == b.uid);
        CHECK(a.text == b.text);
        CHECK(a.author == b.author);
        CHECK(a.group == b.group);
        CHECK(a.color_rgba == b.color_rgba);
        CHECK(close_to(a.stroke_width, b.stroke_width) && close_to(a.font_size, b.font_size));
        CHECK(a.points.size() == b.points.size());
        for (std::size_t k = 0; k < a.points.size(); ++k) {
            CHECK(close_to(a.points[k].first, b.points[k].first) && close_to(a.points[k].second, b.points[k].second));
        }
        if (a.points.empty()) {
            CHECK(close_to(a.rect.left, b.rect.left) && close_to(a.rect.top, b.rect.top));
            CHECK(close_to(a.rect.right, b.rect.right) && close_to(a.rect.bottom, b.rect.bottom));
        }
        CHECK(a.stamp_bitmap.empty() == b.stamp_bitmap.empty());
        CHECK(a.stamp_bitmap.empty() || differing_pixels(a.stamp_bitmap, b.stamp_bitmap) == 0);
    }
    CHECK(differing_pixels(clean, re.render_page(0, 1.0f)) == 0);

    // Annotated and flattened copies look the same (comment icons vary by viewer, so leave them out).
    auto no_comment = ms;
    no_comment.erase(no_comment.begin() + 1);
    CHECK(doc.save_copy(tmp / "nc.pdf", no_comment, &err));
    CHECK(re.save_copy(tmp / "nc_flat.pdf", no_comment, &err, true));
    PdfDocument nc, ncf;
    CHECK(nc.open(tmp / "nc.pdf", &err, false));
    CHECK(ncf.open(tmp / "nc_flat.pdf", &err));
    CHECK(ncf.saved_markups().empty());
    const auto nc_bmp = nc.render_page(0, 1.0f);
    CHECK(differing_pixels(clean, nc_bmp) > 2000);
    const int flat_diff = differing_pixels(nc_bmp, ncf.render_page(0, 1.0f));
    std::cout << "annotated vs flattened: " << flat_diff << " pixels differ\n";
    CHECK(flat_diff >= 0 && flat_diff < 200);

    // Edit, delete and save again: no duplicates, no leftovers.
    auto edited = got;
    edited.erase(edited.begin()); // the pasted section
    edited[1].text = "Changed";   // the text box
    CHECK(re.save_copy(tmp / "second.pdf", edited, &err));
    PdfDocument re2;
    CHECK(re2.open(tmp / "second.pdf", &err));
    CHECK(re2.saved_markups().size() == 11);
    int changed = 0;
    for (const auto& m : re2.saved_markups()) changed += m.text == "Changed" ? 1 : 0;
    CHECK(changed == 1);
    CHECK(re2.save_copy(tmp / "none.pdf", {}, &err));
    PdfDocument none;
    CHECK(none.open(tmp / "none.pdf", &err));
    CHECK(none.saved_markups().empty());
    CHECK(count_type(tmp / "none.pdf", FPDF_ANNOT_POPUP) == 0); // pop-ups go with their comments
    CHECK(count_type(tmp / "second.pdf", FPDF_ANNOT_POPUP) == 1);
    CHECK(differing_pixels(clean, none.render_page(0, 1.0f)) == 0);
    CHECK(re2.save_copy(tmp / "second.pdf", re2.saved_markups(), &err)); // over the open file

    // Another editor moves the box, retypes the comment, and adds an annotation of its own.
    CHECK(edit_externally(marked, tmp / "external.pdf", [](FPDF_PAGE p) {
        for (int i = 0; i < FPDFPage_GetAnnotCount(p); ++i) {
            FPDF_ANNOTATION a = FPDFPage_GetAnnot(p, i);
            const std::string subj = get_string(a, "Subj");
            if (subj == "Box") {
                FS_RECTF r{};
                FPDFAnnot_GetRect(a, &r);
                r.left += 50;
                r.right += 50;
                r.top -= 20;
                r.bottom -= 20;
                FPDFAnnot_SetRect(a, &r);
            } else if (subj == "Comment") {
                set_string(a, "Contents", "Reviewed");
                set_string(a, "OtherAppData", "kept");
            }
            FPDFPage_CloseAnnot(a);
        }
        FPDF_ANNOTATION theirs = FPDFPage_CreateAnnot(p, FPDF_ANNOT_SQUARE);
        const FS_RECTF r{400, 150, 450, 100};
        FPDFAnnot_SetRect(theirs, &r);
        set_string(theirs, "Contents", "Not ours");
        FPDFPage_CloseAnnot(theirs);
    }));
    PdfDocument ext;
    CHECK(ext.open(tmp / "external.pdf", &err));
    CHECK(ext.saved_markups().size() == 12); // theirs is not claimed
    for (const auto& m : ext.saved_markups()) {
        if (m.kind == MarkupKind::BoxRect) {
            CHECK(close_to(m.rect.left, 110, 0.1f) && close_to(m.rect.right, 350, 0.1f));
            CHECK(close_to(m.rect.bottom, 660, 0.1f) && close_to(m.rect.top, 710, 0.1f));
        }
        if (m.kind == MarkupKind::CommentNote) CHECK(m.text == "Reviewed");
    }
    CHECK(ext.save_copy(tmp / "external2.pdf", ext.saved_markups(), &err));
    {
        FPDF_DOCUMENT d = FPDF_LoadDocument((tmp / "external2.pdf").string().c_str(), nullptr);
        CHECK(d != nullptr);
        FPDF_PAGE p = FPDF_LoadPage(d, 0);
        CHECK(FPDFPage_GetAnnotCount(p) == 14);
        int theirs = 0, kept = 0;
        for (int i = 0; i < 14; ++i) {
            FPDF_ANNOTATION a = FPDFPage_GetAnnot(p, i);
            theirs += get_string(a, "Contents") == "Not ours" ? 1 : 0;
            kept += get_string(a, "OtherAppData") == "kept" ? 1 : 0; // unchanged markups keep foreign data
            FPDFPage_CloseAnnot(a);
        }
        FPDF_ClosePage(p);
        FPDF_CloseDocument(d);
        CHECK(theirs == 1 && kept == 1);
    }

    // PDFgear rewrites text this way: line breaks only in /RC, non-breaking spaces, a new box size,
    // and its own drawing for the comment icon.
    CHECK(edit_externally(marked, tmp / "gear.pdf", [](FPDF_PAGE p) {
        for (int i = 0; i < FPDFPage_GetAnnotCount(p); ++i) {
            FPDF_ANNOTATION a = FPDFPage_GetAnnot(p, i);
            const std::string subj = get_string(a, "Subj");
            if (subj == "Text") {
                set_string(a, "Contents", "Line\xA0oneA < B");
                set_string(a, "RC", "<?xml version=\"1.0\"?><body><p><span>Line<span>\xA0</span>one</span></p>"
                                    "<p><span>A &lt; B</span></p><p /></body>");
                const FS_RECTF r{328.2f, 439.5f, 457.8f, 342.1f};
                FPDFAnnot_SetRect(a, &r);
            } else if (subj == "Callout") {
                set_string(a, "Contents", "Edited without touching RC");
            } else if (subj == "Comment") {
                const std::string ap = "0 0 0 rg 0 0 10 10 re f";
                std::vector<FPDF_WCHAR> w(ap.begin(), ap.end());
                w.push_back(0);
                FPDFAnnot_SetAP(a, FPDF_ANNOT_APPEARANCEMODE_NORMAL, w.data());
            }
            FPDFPage_CloseAnnot(a);
        }
    }));
    PdfDocument gear;
    CHECK(gear.open(tmp / "gear.pdf", &err));
    CHECK(gear.saved_markups().size() == 12);
    for (const auto& m : gear.saved_markups()) {
        if (m.kind == MarkupKind::TextBox) {
            CHECK(m.text == "Line one\nA < B");
            CHECK(close_to(m.rect.left, 330.2f, 0.1f) && close_to(m.rect.right, 457.8f, 0.1f));
        }
        if (m.kind == MarkupKind::Callout) CHECK(m.text == "Edited without touching RC");
        if (m.kind == MarkupKind::CommentNote) CHECK(m.color_rgba == 0x2563EBFFu);
    }

    // Extracting and merging pages must not lose markups.
    CHECK(re.extract_pages("1", tmp / "ex.pdf", &err));
    PdfDocument ex;
    CHECK(ex.open(tmp / "ex.pdf", &err));
    CHECK(ex.saved_markups().size() == 12);
    CHECK(ex.save_copy(tmp / "ex_none.pdf", {}, &err));
    CHECK(count_type(tmp / "ex_none.pdf", FPDF_ANNOT_POPUP) == 0);
    CHECK(re.merge_with_pdf(marked, tmp / "mg.pdf", &err));
    PdfDocument mg;
    CHECK(mg.open(tmp / "mg.pdf", &err));
    CHECK(mg.saved_markups().size() == 24);

    // Drawing sheets are often stored rotated, cropped, or with an offset origin. Markups must land
    // where they were drawn, and search and text selection must match what is on screen.
    for (int variant = 1; variant <= 7; ++variant) {
        const int rotation = variant % 4;
        const bool cropped = variant >= 4;
        const auto sheet = tmp / ("sheet" + std::to_string(variant) + ".pdf");
        CHECK(edit_externally(src_pdf, sheet, [&](FPDF_PAGE p) {
            if (cropped) FPDFPage_SetCropBox(p, 30, 50, 590, 770);
            FPDFPage_SetRotation(p, rotation);
        }));
        PdfDocument sd;
        CHECK(sd.open(sheet, &err));
        const auto before = sd.render_page(0, 1.0f);
        float w = 0, h = 0;
        CHECK(sd.page_size_pts(0, w, h));

        // A box drawn 100-200 across and 150-220 down the screen shows up exactly there.
        MarkupItem box{};
        box.kind = MarkupKind::BoxRect;
        box.color_rgba = 0x00FF00FFu;
        box.rect = PdfRect{100, h - 220, 200, h - 150};
        for (const bool flatten : {false, true}) {
            const auto out = tmp / "box.pdf";
            CHECK(sd.save_copy(out, {box}, &err, flatten));
            PdfDocument bd;
            CHECK(bd.open(out, &err, false));
            const auto bmp = bd.render_page(0, 1.0f);
            int x0 = 9999, y0 = 9999, x1 = -1, y1 = -1;
            for (int y = 0; y < bmp.height; ++y) {
                for (int x = 0; x < bmp.width; ++x) {
                    const auto* px = &bmp.bgra[(static_cast<std::size_t>(y) * bmp.width + x) * 4];
                    if (px[1] < 200 || px[0] > 80 || px[2] > 80) continue;
                    x0 = std::min(x0, x);
                    x1 = std::max(x1, x);
                    y0 = std::min(y0, y);
                    y1 = std::max(y1, y);
                }
            }
            CHECK(std::abs(x0 - 100) <= 2 && std::abs(x1 - 200) <= 2 && std::abs(y0 - 150) <= 2 && std::abs(y1 - 220) <= 2);
        }

        // Search boxes cover the word on screen, and selecting that area gives the word back.
        const auto hits = sd.search_text("OFFICE");
        CHECK(!hits.empty() && !hits[0].boxes.empty());
        const PdfRect hb = hits[0].boxes[0];
        CHECK(sd.extract_text_in_rect(0, hb).find("OFFICE") != std::string::npos);
        int dark = 0;
        for (int y = static_cast<int>(h - hb.top); y < static_cast<int>(h - hb.bottom); ++y) {
            for (int x = static_cast<int>(hb.left); x < static_cast<int>(hb.right); ++x) {
                CHECK(x >= 0 && y >= 0 && x < before.width && y < before.height);
                dark += before.bgra[(static_cast<std::size_t>(y) * before.width + x) * 4] < 128 ? 1 : 0;
            }
        }
        CHECK(dark > 20);

        // Every type survives, and annotated and flattened copies match.
        CHECK(sd.save_copy(tmp / "rt.pdf", no_comment, &err));
        CHECK(sd.save_copy(tmp / "rt_flat.pdf", no_comment, &err, true));
        PdfDocument rt, raw, flat;
        CHECK(rt.open(tmp / "rt.pdf", &err));
        CHECK(raw.open(tmp / "rt.pdf", &err, false));
        CHECK(flat.open(tmp / "rt_flat.pdf", &err));
        CHECK(rt.saved_markups().size() == no_comment.size());
        for (std::size_t i = 0; i < no_comment.size(); ++i) {
            const auto& a = no_comment[i];
            const auto& b = rt.saved_markups()[i];
            CHECK(a.kind == b.kind && a.points.size() == b.points.size());
            for (std::size_t k = 0; k < a.points.size(); ++k) {
                CHECK(close_to(a.points[k].first, b.points[k].first) && close_to(a.points[k].second, b.points[k].second));
            }
            if (!a.points.empty()) continue;
            const bool line = a.kind == MarkupKind::Arrow || a.kind == MarkupKind::MeasureLine || a.kind == MarkupKind::Callout;
            const PdfRect ra = line ? a.rect : a.rect.normalized(), rb = line ? b.rect : b.rect.normalized();
            CHECK(close_to(ra.left, rb.left) && close_to(ra.right, rb.right));
            CHECK(close_to(ra.bottom, rb.bottom) && close_to(ra.top, rb.top));
        }
        CHECK(differing_pixels(before, rt.render_page(0, 1.0f)) == 0);
        const int d = differing_pixels(raw.render_page(0, 1.0f), flat.render_page(0, 1.0f));
        if (d != 0) std::cout << "sheet variant " << variant << ": " << d << " pixels differ\n";
        CHECK(d >= 0 && d < 200);
    }

    // One unreadable page in a file must not end the program when markups are drawn into another page.
    {
        const auto broken = tmp / "broken_page.pdf";
        {
            std::ofstream out(broken, std::ios::binary);
            const std::string content = "BT /F1 24 Tf 60 60 Td (Hello) Tj ET";
            out << "%PDF-1.4\n1 0 obj\n<</Type/Catalog/Pages 2 0 R>>\nendobj\n"
                << "2 0 obj\n<</Type/Pages/Kids[3 0 R 6 0 R]/Count 2>>\nendobj\n"
                << "3 0 obj\n<</Type/Page/Parent 2 0 R/MediaBox[0 0 612 792]/Resources<</Font<</F1 5 0 R>>>>/Contents 4 0 R>>\nendobj\n"
                << "4 0 obj\n<</Length " << content.size() << ">>stream\n" << content << "\nendstream\nendobj\n"
                << "5 0 obj\n<</Type/Font/Subtype/Type1/BaseFont/Helvetica>>\nendobj\n"
                << "trailer\n<</Size 6/Root 1 0 R>>\n%%EOF\n"; // page object 6 does not exist
        }
        PdfDocument bd;
        CHECK(bd.open(broken, &err) && bd.page_count() == 2);
        MarkupItem m{};
        m.uid = make_markup_uid();
        m.kind = MarkupKind::Highlight;
        m.rect = {50, 50, 150, 120};
        m.color_rgba = 0xFFCC00FF;
        const std::vector<MarkupItem> one{m};
        const std::vector<ViewPart> view{{&bd, &one, 0, {0, 0, 300, 300}, 0}};
        const auto shot = render_view(view, 1.0f);
        CHECK(shot.width == 300 && shot.height == 300);
        CHECK(shot.bgra[(static_cast<std::size_t>(300 - 100) * 300 + 140) * 4] < 200); // the highlight is there
        CHECK(export_view_pdf(view, tmp / "broken_view.pdf", &err));
        CHECK(bd.export_page_png(0, 1.0f, 0, one, tmp / "broken.png", &err));
        CHECK(!bd.save_copy(tmp / "broken_flat.pdf", one, &err, true) && err.find("Page 2") != std::string::npos);
        CHECK(!std::filesystem::exists(tmp / "broken_flat.pdf"));
        CHECK(bd.save_copy(tmp / "broken_saved.pdf", one, &err));
        PdfDocument again;
        CHECK(again.open(tmp / "broken_saved.pdf", &err) && again.saved_markups().size() == 1);
    }

    // A save that cannot be written reports failure.
    CHECK(!doc.save_copy(tmp / "no_such_dir" / "x.pdf", ms, &err));
    CHECK(!std::filesystem::exists(tmp / "annots.pdf.hb-part"));
    return 0;
}
