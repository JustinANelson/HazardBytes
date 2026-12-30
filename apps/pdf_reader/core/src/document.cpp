#include "hb/files.hpp"
#include "hb/pdf/document.hpp"
#include "hb/image_io.hpp"

#include "annotations.hpp"

#include "fpdf_annot.h"
#include "fpdf_doc.h"
#include "fpdf_edit.h"
#include "fpdf_flatten.h"
#include "fpdf_ppo.h"
#include "fpdf_save.h"
#include "fpdf_text.h"
#include "fpdf_transformpage.h"
#include "fpdfview.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <array>
#include <iterator>
#include <cwctype>
#include <random>
#include <set>
#include <sstream>
#include <tuple>

namespace hb::pdf {

PdfRect PdfRect::normalized() const noexcept {
    PdfRect r{};
    r.left = std::min(left, right);
    r.right = std::max(left, right);
    r.bottom = std::min(bottom, top);
    r.top = std::max(bottom, top);
    return r;
}

float PdfRect::width() const noexcept {
    return std::fabs(right - left);
}

float PdfRect::height() const noexcept {
    return std::fabs(top - bottom);
}

bool PdfRect::contains(float x, float y) const noexcept {
    const PdfRect n = normalized();
    return x >= n.left && x <= n.right && y >= n.bottom && y <= n.top;
}

const char* markup_kind_name(MarkupKind kind) {
    switch (kind) {
        case MarkupKind::StampPaste: return "Paste";
        case MarkupKind::CommentNote: return "Comment";
        case MarkupKind::TextBox: return "Text";
        case MarkupKind::Highlight: return "Highlight";
        case MarkupKind::BoxRect: return "Box";
        case MarkupKind::Arrow: return "Arrow";
        case MarkupKind::Freehand: return "Ink";
        case MarkupKind::RevisionCloud: return "Cloud";
        case MarkupKind::MeasureLine: return "Measure";
        case MarkupKind::AreaPolygon: return "Area";
        case MarkupKind::CountPin: return "Count";
        case MarkupKind::Callout: return "Callout";
    }
    return "Markup";
}

namespace detail {

static std::recursive_mutex g_pdfium_mutex; // PDFium is not thread-safe
static int g_pdfium_refs = 0;

static void acquire_pdfium() {
    std::lock_guard<std::recursive_mutex> lock(g_pdfium_mutex);
    if (g_pdfium_refs++ == 0) {
        FPDF_InitLibrary();
    }
}

static void release_pdfium() {
    std::lock_guard<std::recursive_mutex> lock(g_pdfium_mutex);
    if (g_pdfium_refs > 0 && --g_pdfium_refs == 0) {
        FPDF_DestroyLibrary();
    }
}

std::string utf16_to_utf8(const unsigned short* data, std::size_t code_units) {
    std::string out;
    out.reserve(code_units);
    std::size_t i = 0;
    while (i < code_units) {
        std::uint32_t cp = data[i++];
        if (cp == 0) {
            break;
        }
        if (cp >= 0xD800 && cp <= 0xDBFF && i < code_units) {
            const std::uint32_t low = data[i];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                ++i;
                cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
            }
        }
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

std::vector<FPDF_WCHAR> utf8_to_utf16(std::string_view s) {
    std::vector<FPDF_WCHAR> out;
    out.reserve(s.size() + 1);
    std::size_t i = 0;
    while (i < s.size()) {
        std::uint32_t cp = 0;
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if ((b0 & 0x80u) == 0) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < s.size()) {
            cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < s.size()) {
            cp = ((b0 & 0x0Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < s.size()) {
            cp = ((b0 & 0x07u) << 18) |
                 ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            i += 4;
        } else {
            i += 1;
            continue;
        }

        if (cp <= 0xFFFFu) {
            out.push_back(static_cast<FPDF_WCHAR>(cp));
        } else {
            cp -= 0x10000u;
            out.push_back(static_cast<FPDF_WCHAR>(0xD800u | (cp >> 10)));
            out.push_back(static_cast<FPDF_WCHAR>(0xDC00u | (cp & 0x3FFu)));
        }
    }
    out.push_back(0);
    return out;
}

void unpack_rgba(std::uint32_t rgba, unsigned int& r, unsigned int& g, unsigned int& b, unsigned int& a) {
    r = (rgba >> 24) & 0xFFu;
    g = (rgba >> 16) & 0xFFu;
    b = (rgba >> 8) & 0xFFu;
    a = rgba & 0xFFu;
}

static void read_bookmarks_recursive(FPDF_DOCUMENT doc,
                              FPDF_BOOKMARK parent,
                              int depth,
                              std::vector<BookmarkItem>& out) {
    if (depth > 16) {
        return;
    }
    FPDF_BOOKMARK bm = FPDFBookmark_GetFirstChild(doc, parent);
    while (bm != nullptr) {
        BookmarkItem item{};
        item.depth = depth;
        const unsigned long bytes = FPDFBookmark_GetTitle(bm, nullptr, 0);
        if (bytes >= 2) {
            std::vector<unsigned short> buf(bytes / 2 + 1, 0);
            FPDFBookmark_GetTitle(bm, buf.data(), bytes);
            item.title = utf16_to_utf8(buf.data(), buf.size());
        }
        FPDF_DEST dest = FPDFBookmark_GetDest(doc, bm);
        if (dest != nullptr) {
            item.page_index = std::max(0, FPDFDest_GetDestPageIndex(doc, dest));
        }
        out.push_back(std::move(item));
        read_bookmarks_recursive(doc, bm, depth + 1, out);
        bm = FPDFBookmark_GetNextSibling(doc, bm);
    }
}

struct BufferWriter : public FPDF_FILEWRITE {
    std::vector<std::uint8_t> bytes;
};

static int write_block_callback(FPDF_FILEWRITE* pThis, const void* pData, unsigned long size) {
    auto* w = static_cast<BufferWriter*>(pThis);
    const auto* p = static_cast<const std::uint8_t*>(pData);
    w->bytes.insert(w->bytes.end(), p, p + size);
    return 1;
}

static bool serialize(FPDF_DOCUMENT doc, std::vector<std::uint8_t>& out) {
    BufferWriter writer{};
    writer.version = 1;
    writer.WriteBlock = write_block_callback;
    if (!FPDF_SaveAsCopy(doc, &writer, 0) || writer.bytes.empty()) return false;
    out = std::move(writer.bytes);
    return true;
}

// The file is only replaced once the new one is complete, so a failed save never damages it.
static bool write_bytes(const std::filesystem::path& out_path, const std::vector<std::uint8_t>& bytes, std::string* error_out) {
    return hb::write_file_atomic(out_path, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}, error_out);
}

static FPDF_DOCUMENT load_scratch(std::vector<std::uint8_t>& bytes) {
    return FPDF_LoadMemDocument64(bytes.data(), bytes.size(), nullptr);
}

// PDFium ends the whole program if FPDFPage_GenerateContent() is called while any page of the document,
// not only the one being changed, is unreadable. Returns the first such page, or -1.
static int first_unreadable_page(FPDF_DOCUMENT doc) {
    const int pages = FPDF_GetPageCount(doc);
    for (int i = 0; i < pages; ++i) {
        FS_SIZEF size{};
        if (!FPDF_GetPageSizeByIndexF(doc, i, &size)) return i;
    }
    return -1;
}

// Moves the page to a document of its own if the one it is in has unreadable pages, so it can be drawn on.
// False if that is not possible; `doc` stays valid either way.
static bool isolate_from_unreadable_pages(FPDF_DOCUMENT& doc, int& page_index) {
    if (first_unreadable_page(doc) < 0) return true;
    FPDF_DOCUMENT single = FPDF_CreateNewDocument();
    if (single == nullptr) return false;
    const std::string number = std::to_string(page_index + 1);
    if (!FPDF_ImportPages(single, doc, number.c_str(), 0)) {
        FPDF_CloseDocument(single);
        return false;
    }
    FPDF_CloseDocument(doc);
    doc = single;
    page_index = 0;
    return true;
}

void build_markup_objects(FPDF_DOCUMENT doc, FPDF_PAGE page, const MarkupItem& m,
                          const std::function<void(FPDF_PAGEOBJECT)>& emit) {
    unsigned int r = 225, g = 29, b = 72, a = 255;
    unpack_rgba(m.color_rgba, r, g, b, a);
    const PdfRect nr = m.rect.normalized();

    switch (m.kind) {
        case MarkupKind::StampPaste: {
            if (m.stamp_bitmap.empty() || nr.width() < 1.0f || nr.height() < 1.0f) {
                break;
            }
            const int bw = m.stamp_bitmap->width;
            const int bh = m.stamp_bitmap->height;
            std::vector<std::uint8_t> copy_buf = m.stamp_bitmap->bgra;
            FPDF_BITMAP bmp = FPDFBitmap_CreateEx(bw, bh, FPDFBitmap_BGRA, copy_buf.data(), bw * 4);
            if (bmp == nullptr) {
                break;
            }
            FPDF_PAGEOBJECT img = FPDFPageObj_NewImageObj(doc);
            if (img != nullptr) {
                FPDFImageObj_SetBitmap(&page, 1, img, bmp);
                FPDFImageObj_SetMatrix(img, nr.width(), 0.0f, 0.0f, nr.height(), nr.left, nr.bottom);
                emit(img);
            }
            FPDFBitmap_Destroy(bmp);
            break;
        }
        case MarkupKind::TextBox: {
            if (m.text.empty()) {
                break;
            }
            // Split lines so multi-line text boxes render properly in the saved PDF.
            std::istringstream iss(m.text);
            std::string line;
            float y_pos = nr.top - m.font_size;
            while (std::getline(iss, line)) {
                if (!line.empty()) {
                    FPDF_PAGEOBJECT txt = FPDFPageObj_NewTextObj(doc, "Helvetica", m.font_size);
                    if (txt != nullptr) {
                        auto wline = utf8_to_utf16(line);
                        FPDFText_SetText(txt, wline.data());
                        FPDFPageObj_SetFillColor(txt, r, g, b, a);
                        FPDFPageObj_Transform(txt, 1.0, 0.0, 0.0, 1.0, nr.left, y_pos);
                        emit(txt);
                    }
                }
                y_pos -= m.font_size * 1.25f;
            }
            break;
        }
        case MarkupKind::CommentNote:
            break; // always an annotation; viewers draw their own icon
        case MarkupKind::Highlight: {
            if (nr.width() < 0.5f || nr.height() < 0.5f) {
                break;
            }
            FPDF_PAGEOBJECT obj = FPDFPageObj_CreateNewRect(nr.left, nr.bottom, nr.width(), nr.height());
            if (obj != nullptr) {
                FPDFPageObj_SetFillColor(obj, r, g, b, 96);
                FPDFPath_SetDrawMode(obj, FPDF_FILLMODE_WINDING, 0);
                emit(obj);
            }
            break;
        }
        case MarkupKind::BoxRect: {
            if (nr.width() < 0.5f || nr.height() < 0.5f) {
                break;
            }
            FPDF_PAGEOBJECT obj = FPDFPageObj_CreateNewRect(nr.left, nr.bottom, nr.width(), nr.height());
            if (obj != nullptr) {
                FPDFPageObj_SetStrokeColor(obj, r, g, b, a);
                FPDFPageObj_SetStrokeWidth(obj, m.stroke_width);
                FPDFPath_SetDrawMode(obj, FPDF_FILLMODE_NONE, 1);
                emit(obj);
            }
            break;
        }
        case MarkupKind::Arrow: {
            const float x0 = m.rect.left;
            const float y0 = m.rect.bottom;
            const float x1 = m.rect.right;
            const float y1 = m.rect.top;
            const float dx = x1 - x0;
            const float dy = y1 - y0;
            const float len = std::hypot(dx, dy);
            if (len < 1.0f) {
                break;
            }
            const float ux = dx / len;
            const float uy = dy / len;
            const float head = std::max(8.0f, m.stroke_width * 4.5f);
            const float wing = head * 0.55f;
            const float bx = x1 - ux * head;
            const float by = y1 - uy * head;

            FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(x0, y0);
            if (path != nullptr) {
                FPDFPath_LineTo(path, x1, y1);
                FPDFPath_MoveTo(path, bx - uy * wing, by + ux * wing);
                FPDFPath_LineTo(path, x1, y1);
                FPDFPath_LineTo(path, bx + uy * wing, by - ux * wing);
                FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, 1);
                FPDFPageObj_SetStrokeColor(path, r, g, b, a);
                FPDFPageObj_SetStrokeWidth(path, m.stroke_width);
                emit(path);
            }
            break;
        }
        case MarkupKind::Freehand: {
            if (m.points.size() < 2) {
                break;
            }
            FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(m.points[0].first, m.points[0].second);
            if (path != nullptr) {
                for (std::size_t i = 1; i < m.points.size(); ++i) {
                    FPDFPath_LineTo(path, m.points[i].first, m.points[i].second);
                }
                FPDFPageObj_SetLineJoin(path, FPDF_LINEJOIN_ROUND);
                FPDFPageObj_SetLineCap(path, FPDF_LINECAP_ROUND);
                FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, 1);
                FPDFPageObj_SetStrokeColor(path, r, g, b, a);
                FPDFPageObj_SetStrokeWidth(path, m.stroke_width);
                emit(path);
            }
            break;
        }
        case MarkupKind::RevisionCloud: {
            const float arc_r = std::max(8.0f, m.stroke_width * 4.5f);
            const auto pts = generate_revision_cloud_points(nr, arc_r);
            if (pts.size() < 3) {
                break;
            }
            FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(pts[0].first, pts[0].second);
            if (path != nullptr) {
                for (std::size_t i = 1; i < pts.size(); ++i) {
                    FPDFPath_LineTo(path, pts[i].first, pts[i].second);
                }
                FPDFPath_Close(path);
                FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, 1);
                FPDFPageObj_SetStrokeColor(path, r, g, b, a);
                FPDFPageObj_SetStrokeWidth(path, m.stroke_width);
                emit(path);
            }
            break;
        }
        case MarkupKind::MeasureLine: {
            const float x0 = m.rect.left;
            const float y0 = m.rect.bottom;
            const float x1 = m.rect.right;
            const float y1 = m.rect.top;
            const float dx = x1 - x0;
            const float dy = y1 - y0;
            const float len = std::hypot(dx, dy);
            if (len < 1.0f) {
                break;
            }
            const float nx = -dy / len;
            const float ny = dx / len;
            const float tick = std::max(5.0f, m.stroke_width * 3.0f);

            FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(x0, y0);
            if (path != nullptr) {
                FPDFPath_LineTo(path, x1, y1);
                FPDFPath_MoveTo(path, x0 - nx * tick, y0 - ny * tick);
                FPDFPath_LineTo(path, x0 + nx * tick, y0 + ny * tick);
                FPDFPath_MoveTo(path, x1 - nx * tick, y1 - ny * tick);
                FPDFPath_LineTo(path, x1 + nx * tick, y1 + ny * tick);
                FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, 1);
                FPDFPageObj_SetStrokeColor(path, r, g, b, a);
                FPDFPageObj_SetStrokeWidth(path, m.stroke_width);
                emit(path);
            }
            if (!m.text.empty()) {
                FPDF_PAGEOBJECT txt = FPDFPageObj_NewTextObj(doc, "Helvetica", std::max(10.0f, m.font_size));
                if (txt != nullptr) {
                    auto wtxt = utf8_to_utf16(m.text);
                    FPDFText_SetText(txt, wtxt.data());
                    FPDFPageObj_SetFillColor(txt, r, g, b, a);
                    const float mx = (x0 + x1) * 0.5f + nx * (tick + 3.0f);
                    const float my = (y0 + y1) * 0.5f + ny * (tick + 3.0f);
                    FPDFPageObj_Transform(txt, 1.0, 0.0, 0.0, 1.0, mx, my);
                    emit(txt);
                }
            }
            break;
        }
        case MarkupKind::AreaPolygon: {
            if (m.points.size() < 3) break;
            FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(m.points[0].first, m.points[0].second);
            if (path != nullptr) {
                for (std::size_t i = 1; i < m.points.size(); ++i) {
                    FPDFPath_LineTo(path, m.points[i].first, m.points[i].second);
                }
                FPDFPath_Close(path);
                FPDFPageObj_SetFillColor(path, r, g, b, 56);
                FPDFPageObj_SetStrokeColor(path, r, g, b, a);
                FPDFPageObj_SetStrokeWidth(path, m.stroke_width);
                FPDFPath_SetDrawMode(path, FPDF_FILLMODE_WINDING, 1);
                emit(path);
            }
            if (!m.text.empty()) {
                float cx = 0.0f, cy = 0.0f;
                for (const auto& [px, py] : m.points) { cx += px; cy += py; }
                cx /= static_cast<float>(m.points.size());
                cy /= static_cast<float>(m.points.size());
                FPDF_PAGEOBJECT txt = FPDFPageObj_NewTextObj(doc, "Helvetica", std::max(10.0f, m.font_size));
                if (txt != nullptr) {
                    auto wtxt = utf8_to_utf16(m.text);
                    FPDFText_SetText(txt, wtxt.data());
                    FPDFPageObj_SetFillColor(txt, r, g, b, 255);
                    FPDFPageObj_Transform(txt, 1.0, 0.0, 0.0, 1.0, cx - 28.0f, cy);
                    emit(txt);
                }
            }
            break;
        }
        case MarkupKind::CountPin: {
            const float cx = (nr.left + nr.right) * 0.5f;
            const float cy = (nr.bottom + nr.top) * 0.5f;
            const float rad = std::max(9.0f, m.font_size * 0.72f);
            constexpr float kPi = 3.14159265358979323846f;
            constexpr int kSegs = 20;
            FPDF_PAGEOBJECT circle = FPDFPageObj_CreateNewPath(cx + rad, cy);
            if (circle != nullptr) {
                for (int i = 1; i < kSegs; ++i) {
                    const float ang = 2.0f * kPi * static_cast<float>(i) / static_cast<float>(kSegs);
                    FPDFPath_LineTo(circle, cx + std::cos(ang) * rad, cy + std::sin(ang) * rad);
                }
                FPDFPath_Close(circle);
                FPDFPageObj_SetFillColor(circle, r, g, b, 235);
                FPDFPageObj_SetStrokeColor(circle, 255, 255, 255, 255);
                FPDFPageObj_SetStrokeWidth(circle, 1.2f);
                FPDFPath_SetDrawMode(circle, FPDF_FILLMODE_WINDING, 1);
                emit(circle);
            }
            if (!m.text.empty()) {
                const float fsz = std::max(8.5f, rad * 0.95f);
                FPDF_PAGEOBJECT txt = FPDFPageObj_NewTextObj(doc, "Helvetica", fsz);
                if (txt != nullptr) {
                    auto wtxt = utf8_to_utf16(m.text);
                    FPDFText_SetText(txt, wtxt.data());
                    FPDFPageObj_SetFillColor(txt, 255, 255, 255, 255);
                    FPDFPageObj_Transform(txt, 1.0, 0.0, 0.0, 1.0, cx - fsz * 0.35f * static_cast<float>(m.text.size()), cy - fsz * 0.32f);
                    emit(txt);
                }
            }
            break;
        }
        case MarkupKind::Callout: {
            // Leader arrow from tail (right, top) to target tip (left, bottom) + text label at tail
            const float tx = m.rect.right, ty = m.rect.top;
            const float px = m.rect.left, py = m.rect.bottom;
            const float dx = px - tx, dy = py - ty;
            const float len = std::hypot(dx, dy);
            if (len > 1.0f) {
                const float ux = dx / len, uy = dy / len;
                const float head = std::max(8.0f, m.stroke_width * 4.2f), wing = head * 0.52f;
                const float bx = px - ux * head, by = py - uy * head;
                FPDF_PAGEOBJECT path = FPDFPageObj_CreateNewPath(tx, ty);
                if (path != nullptr) {
                    FPDFPath_LineTo(path, px, py);
                    FPDFPath_MoveTo(path, bx - uy * wing, by + ux * wing);
                    FPDFPath_LineTo(path, px, py);
                    FPDFPath_LineTo(path, bx + uy * wing, by - ux * wing);
                    FPDFPath_SetDrawMode(path, FPDF_FILLMODE_NONE, 1);
                    FPDFPageObj_SetStrokeColor(path, r, g, b, a);
                    FPDFPageObj_SetStrokeWidth(path, m.stroke_width);
                    emit(path);
                }
            }
            if (!m.text.empty()) {
                FPDF_PAGEOBJECT txt = FPDFPageObj_NewTextObj(doc, "Helvetica", std::max(10.0f, m.font_size));
                if (txt != nullptr) {
                    auto wtxt = utf8_to_utf16(m.text);
                    FPDFText_SetText(txt, wtxt.data());
                    FPDFPageObj_SetFillColor(txt, r, g, b, a);
                    FPDFPageObj_Transform(txt, 1.0, 0.0, 0.0, 1.0, tx + 4.0f, ty + 2.0f);
                    emit(txt);
                }
            }
            break;
        }
    }
}

// Draws the markup into the page content itself. Used for flattened PDFs and PNG export.
static void burn_markup_into_page(FPDF_DOCUMENT doc, FPDF_PAGE page, const MarkupItem& m) {
    const PageSpace space = PageSpace::of(page);
    if (m.kind == MarkupKind::CommentNote) {
        unsigned int r = 0, g = 0, b = 0, a = 0;
        unpack_rgba(m.color_rgba, r, g, b, a);
        const PdfRect nr = m.rect.normalized();
        FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(page, FPDF_ANNOT_TEXT);
        if (annot != nullptr) {
            const PdfRect icon = space.to_file(PdfRect{nr.left, nr.top - 20.0f, nr.left + 20.0f, nr.top}).normalized();
            const FS_RECTF ar{icon.left, icon.top, icon.right, icon.bottom};
            FPDFAnnot_SetRect(annot, &ar);
            FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, r, g, b, 255);
            if (!m.text.empty()) {
                auto wtxt = utf8_to_utf16(m.text);
                FPDFAnnot_SetStringValue(annot, "Contents", wtxt.data());
            }
            if (!m.author.empty()) {
                auto wauth = utf8_to_utf16(m.author);
                FPDFAnnot_SetStringValue(annot, "T", wauth.data());
            }
            FPDFPage_CloseAnnot(annot);
        }
        return;
    }
    build_markup_objects(doc, page, m, [&](FPDF_PAGEOBJECT obj) {
        FPDFPageObj_Transform(obj, space.a, space.b, space.c, space.d, space.e, space.f);
        FPDFPage_InsertObject(page, obj);
    });
}

// Removes HazardBytes markups from a page. `keep` is asked about each one first.
static void remove_saved_markups(FPDF_DOCUMENT doc, FPDF_PAGE page, int page_index,
                                 const std::function<bool(const MarkupItem&)>& keep) {
    for (int i = FPDFPage_GetAnnotCount(page) - 1; i >= 0; --i) {
        FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, i);
        if (annot == nullptr) continue;
        MarkupItem m{};
        const bool ours = read_markup_annotation(doc, page, annot, page_index, m);
        FPDFPage_CloseAnnot(annot);
        if (ours && !keep(m)) remove_annotation_with_popup(page, i);
    }
}

} // namespace detail

using namespace detail;

std::string make_markup_uid() {
    static std::mt19937_64 rng{(static_cast<std::uint64_t>(std::random_device{}()) << 32) ^ std::random_device{}()};
    char buf[32];
    std::snprintf(buf, sizeof(buf), "hb-%016llx", static_cast<unsigned long long>(rng()));
    return buf;
}

PdfDocument::PdfDocument() {
    acquire_pdfium();
}

PdfDocument::~PdfDocument() {
    close();
    release_pdfium();
}

bool PdfDocument::open(const std::filesystem::path& path, std::string* error_out, bool import_markups) {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        if (error_out != nullptr) *error_out = "Unable to open PDF file.";
        return false;
    }
    const std::streamsize sz = in.tellg();
    if (sz <= 0) {
        if (error_out != nullptr) *error_out = "PDF file is empty.";
        return false;
    }
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    if (!in.read(reinterpret_cast<char*>(bytes.data()), sz)) {
        if (error_out != nullptr) *error_out = "Failed to read PDF bytes.";
        return false;
    }

    FPDF_DOCUMENT d = FPDF_LoadMemDocument64(bytes.data(), bytes.size(), nullptr);
    if (d == nullptr) {
        const unsigned long err = FPDF_GetLastError();
        if (error_out != nullptr) {
            *error_out = (err == FPDF_ERR_PASSWORD)
                             ? "PDF is password-protected."
                             : ("PDFium failed to load document (error " + std::to_string(err) + ").");
        }
        return false;
    }

    const std::filesystem::path opened = path; // close() clears path_, which `path` may refer to
    close();
    file_bytes_ = std::move(bytes); // the data itself stays where PDFium is reading it
    doc_ = d;
    page_count_ = FPDF_GetPageCount(d);
    page_sizes_.assign(static_cast<std::size_t>(std::max(0, page_count_)), {0.0f, 0.0f});
    for (int i = 0; i < page_count_; ++i) { // read once, so asking for a size never waits for a drawing
        FS_SIZEF size{};
        if (FPDF_GetPageSizeByIndexF(d, i, &size)) page_sizes_[static_cast<std::size_t>(i)] = {size.width, size.height};
    }
    continue_in(opened);

    if (import_markups && may_contain_markups(file_bytes_)) {
        const int pages = FPDF_GetPageCount(d);
        for (int pi = 0; pi < pages; ++pi) {
            FPDF_PAGE page = FPDF_LoadPage(d, pi);
            if (page == nullptr) continue;
            const std::size_t first = saved_markups_.size();
            remove_saved_markups(d, page, pi, [this](const MarkupItem& m) {
                saved_markups_.push_back(m);
                return false;
            });
            std::reverse(saved_markups_.begin() + static_cast<std::ptrdiff_t>(first), saved_markups_.end());
            FPDF_ClosePage(page);
        }
    }
    return true;
}

void PdfDocument::close() {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    close_loaded_pages();
    if (doc_ != nullptr) {
        FPDF_CloseDocument(static_cast<FPDF_DOCUMENT>(doc_));
        doc_ = nullptr;
    }
    file_bytes_.clear();
    saved_markups_.clear();
    page_count_ = 0;
    page_sizes_.clear();
    path_.clear();
    has_loaded_mtime_ = false;
}

void PdfDocument::continue_in(const std::filesystem::path& saved_copy) {
    path_ = saved_copy;
    std::error_code ec;
    loaded_mtime_ = std::filesystem::last_write_time(path_, ec);
    has_loaded_mtime_ = !ec;
}

bool PdfDocument::has_changed_on_disk() const {
    if (doc_ == nullptr || path_.empty() || !has_loaded_mtime_) return false;
    std::error_code ec;
    const auto now_mt = std::filesystem::last_write_time(path_, ec);
    return !ec && now_mt != loaded_mtime_;
}

int PdfDocument::page_count() const {
    return page_count_;
}

bool PdfDocument::page_size_pts(int page_index, float& width, float& height) const {
    if (page_index < 0 || page_index >= page_count_) {
        return false;
    }
    const auto& known = page_sizes_[static_cast<std::size_t>(page_index)];
    if (known.first <= 0.0f) return false;
    width = known.first;
    height = known.second;
    return true;
}

void* PdfDocument::loaded_page(int page_index) const {
    const auto it = std::find_if(loaded_pages_.begin(), loaded_pages_.end(), [&](const auto& p) { return p.first == page_index; });
    if (it != loaded_pages_.end()) {
        std::rotate(it, it + 1, loaded_pages_.end());
        return loaded_pages_.back().second;
    }
    FPDF_PAGE page = FPDF_LoadPage(static_cast<FPDF_DOCUMENT>(doc_), page_index);
    if (page == nullptr) return nullptr;
    if (loaded_pages_.size() >= kLoadedPages) {
        FPDF_ClosePage(static_cast<FPDF_PAGE>(loaded_pages_.front().second));
        loaded_pages_.erase(loaded_pages_.begin());
    }
    loaded_pages_.emplace_back(page_index, page);
    return page;
}

void PdfDocument::close_loaded_pages() const {
    for (const auto& [index, page] : loaded_pages_) FPDF_ClosePage(static_cast<FPDF_PAGE>(page));
    loaded_pages_.clear();
}

PageBitmap PdfDocument::render_region(int page_index, float scale, int rotation_steps,
                                      int x, int y, int width, int height) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    PageBitmap out{};
    if (doc_ == nullptr || page_index < 0 || page_index >= page_count() || scale <= 0.0f ||
        width <= 0 || height <= 0 || width > 16384 || height > 16384) {
        return out;
    }
    auto page = static_cast<FPDF_PAGE>(loaded_page(page_index));
    if (page == nullptr) {
        return out;
    }
    const int rot = ((rotation_steps % 4) + 4) % 4;
    float pw = FPDF_GetPageWidthF(page) * scale;
    float ph = FPDF_GetPageHeightF(page) * scale;
    if (rot == 1 || rot == 3) std::swap(pw, ph);
    out.width = width;
    out.height = height;
    out.bgra.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u, 255);
    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(width, height, FPDFBitmap_BGRA, out.bgra.data(), width * 4);
    if (bmp != nullptr) {
        FPDFBitmap_FillRect(bmp, 0, 0, width, height, 0xFFFFFFFFu);
        FPDF_RenderPageBitmap(bmp, page, -x, -y, std::max(1, static_cast<int>(std::ceil(pw))),
                              std::max(1, static_cast<int>(std::ceil(ph))), rot, FPDF_ANNOT);
        FPDFBitmap_Destroy(bmp);
    } else {
        out = {};
    }
    return out;
}

PageBitmap PdfDocument::render_page(int page_index, float scale, int rotation_steps, bool keep_loaded) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    PageBitmap out{};
    if (doc_ == nullptr || page_index < 0 || page_index >= page_count()) {
        return out;
    }
    const bool passing = !keep_loaded && std::none_of(loaded_pages_.begin(), loaded_pages_.end(),
                                                      [&](const auto& p) { return p.first == page_index; });
    FPDF_PAGE page = passing ? FPDF_LoadPage(static_cast<FPDF_DOCUMENT>(doc_), page_index)
                             : static_cast<FPDF_PAGE>(loaded_page(page_index));
    if (page == nullptr) {
        return out;
    }

    const int rot = ((rotation_steps % 4) + 4) % 4;
    float pw = static_cast<float>(FPDF_GetPageWidthF(page));
    float ph = static_cast<float>(FPDF_GetPageHeightF(page));
    if (rot == 1 || rot == 3) {
        std::swap(pw, ph);
    }

    float eff_scale = std::max(0.1f, scale);
    const float max_dim = kMaxPagePixels;
    if (pw * eff_scale > max_dim) eff_scale = max_dim / pw;
    if (ph * eff_scale > max_dim) eff_scale = max_dim / ph;

    const int bw = std::max(1, static_cast<int>(std::ceil(pw * eff_scale)));
    const int bh = std::max(1, static_cast<int>(std::ceil(ph * eff_scale)));

    out.width = bw;
    out.height = bh;
    out.bgra.resize(static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh) * 4u, 255);

    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(bw, bh, FPDFBitmap_BGRA, out.bgra.data(), bw * 4);
    if (bmp != nullptr) {
        FPDFBitmap_FillRect(bmp, 0, 0, bw, bh, 0xFFFFFFFFu);
        FPDF_RenderPageBitmap(bmp, page, 0, 0, bw, bh, rot, FPDF_ANNOT);
        FPDFBitmap_Destroy(bmp);
    } else {
        out = {};
    }

    if (passing) FPDF_ClosePage(page);
    return out;
}

PageBitmap PdfDocument::copy_region(int page_index, PdfRect pdf_rect, float dpi_scale) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    PageBitmap out{};
    if (doc_ == nullptr || page_index < 0 || page_index >= page_count()) {
        return out;
    }
    const PdfRect nr = pdf_rect.normalized();
    if (nr.width() < 2.0f || nr.height() < 2.0f) {
        return out;
    }

    FPDF_PAGE page = FPDF_LoadPage(static_cast<FPDF_DOCUMENT>(doc_), page_index);
    if (page == nullptr) {
        return out;
    }
    const float ph = static_cast<float>(FPDF_GetPageHeightF(page));

    float eff_scale = std::clamp(dpi_scale, 0.5f, 4.0f);
    const float max_dim = 2048.0f;
    if (nr.width() * eff_scale > max_dim) eff_scale = max_dim / nr.width();
    if (nr.height() * eff_scale > max_dim) eff_scale = max_dim / nr.height();

    const int bw = std::max(1, static_cast<int>(std::ceil(nr.width() * eff_scale)));
    const int bh = std::max(1, static_cast<int>(std::ceil(nr.height() * eff_scale)));

    out.width = bw;
    out.height = bh;
    out.bgra.resize(static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh) * 4u, 255);

    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(bw, bh, FPDFBitmap_BGRA, out.bgra.data(), bw * 4);
    if (bmp != nullptr) {
        FPDFBitmap_FillRect(bmp, 0, 0, bw, bh, 0xFFFFFFFFu);
        // Device pixel coords (origin top-left): offset the full rendered page so (nr.left, nr.top) lands at (0, 0).
        FS_MATRIX matrix{};
        matrix.a = eff_scale;
        matrix.b = 0.0f;
        matrix.c = 0.0f;
        matrix.d = eff_scale;
        matrix.e = -nr.left * eff_scale;
        matrix.f = -(ph - nr.top) * eff_scale;
        FS_RECTF clip{0.0f, 0.0f, static_cast<float>(bw), static_cast<float>(bh)};
        FPDF_RenderPageBitmapWithMatrix(bmp, page, &matrix, &clip, FPDF_ANNOT);
        FPDFBitmap_Destroy(bmp);
    } else {
        out = {};
    }

    FPDF_ClosePage(page);
    return out;
}

std::vector<BookmarkItem> PdfDocument::read_outline() const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    std::vector<BookmarkItem> out;
    if (doc_ == nullptr) {
        return out;
    }
    read_bookmarks_recursive(static_cast<FPDF_DOCUMENT>(doc_), nullptr, 0, out);
    return out;
}

std::vector<SheetLink> PdfDocument::read_links(int page_index) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    std::vector<SheetLink> out;
    if (doc_ == nullptr || page_index < 0 || page_index >= page_count()) return out;
    const auto doc = static_cast<FPDF_DOCUMENT>(doc_);
    FPDF_PAGE page = FPDF_LoadPage(doc, page_index);
    if (page == nullptr) return out;
    const PageSpace space = PageSpace::of(page);
    int pos = 0;
    FPDF_LINK link = nullptr;
    while (FPDFLink_Enumerate(page, &pos, &link)) {
        FPDF_DEST dest = FPDFLink_GetDest(doc, link);
        if (dest == nullptr) {
            FPDF_ACTION action = FPDFLink_GetAction(link);
            if (action != nullptr && FPDFAction_GetType(action) == PDFACTION_GOTO) dest = FPDFAction_GetDest(doc, action);
        }
        FS_RECTF r{};
        if (dest == nullptr || !FPDFLink_GetAnnotRect(link, &r)) continue;
        SheetLink found;
        found.target_page = FPDFDest_GetDestPageIndex(doc, dest);
        if (found.target_page < 0 || found.target_page >= page_count()) continue;
        found.box = space.to_display(PdfRect{r.left, r.bottom, r.right, r.top}).normalized();
        FPDF_BOOL has_x = 0, has_y = 0, has_zoom = 0;
        float x = 0.0f, y = 0.0f, zoom = 0.0f;
        if (FPDFDest_GetLocationInPage(dest, &has_x, &has_y, &has_zoom, &x, &y, &zoom) && has_x && has_y) {
            if (FPDF_PAGE target = FPDF_LoadPage(doc, found.target_page)) {
                std::tie(found.spot_x, found.spot_y) = PageSpace::of(target).to_display(x, y);
                found.has_spot = true;
                FPDF_ClosePage(target);
            }
        }
        out.push_back(std::move(found));
    }
    FPDF_ClosePage(page);
    return out;
}

std::string PdfDocument::page_label(int page_index) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    if (doc_ == nullptr || page_index < 0 || page_index >= page_count()) return {};
    const auto doc = static_cast<FPDF_DOCUMENT>(doc_);
    const unsigned long bytes = FPDF_GetPageLabel(doc, page_index, nullptr, 0);
    if (bytes <= 2) return {};
    std::vector<unsigned short> buf(bytes / 2 + 1, 0);
    FPDF_GetPageLabel(doc, page_index, buf.data(), bytes);
    return utf16_to_utf8(buf.data(), buf.size());
}

// One plain form for characters that drawings and keyboards write differently.
static char16_t plain_char(char16_t c) {
    switch (c) {
        case 0x2018: case 0x2019: case 0x2032: return u'\'';
        case 0x201C: case 0x201D: case 0x2033: return u'"';
        case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: return u'-';
        default: return c;
    }
}

static bool is_blank(char16_t c) {
    return c == u' ' || (c >= 9 && c <= 13) || c == 0xA0 || (c >= 0x2000 && c <= 0x200B) || c == 0x3000;
}

PageText PdfDocument::read_page_text(int page_index) const {
    PageText out;
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    if (doc_ == nullptr || page_index < 0 || page_index >= page_count()) return out;
    FPDF_PAGE page = FPDF_LoadPage(static_cast<FPDF_DOCUMENT>(doc_), page_index);
    if (page == nullptr) return out;
    FPDF_TEXTPAGE tp = FPDFText_LoadPage(page);
    {
        const PageSpace space = PageSpace::of(page);
        const int count = tp != nullptr ? FPDFText_CountChars(tp) : 0;
        out.text.reserve(static_cast<std::size_t>(std::max(0, count)));
        out.boxes.reserve(static_cast<std::size_t>(std::max(0, count)));
        auto quarter = [](float v) { return static_cast<std::int16_t>(std::clamp(std::round(v * 4.0f), -32000.0f, 32000.0f)); };
        for (int i = 0; i < count; ++i) {
            const unsigned int u = FPDFText_GetUnicode(tp, i);
            if (u > 0xFFFF || u == 0xFFFE || u == 0xFFFF) continue;
            const char16_t ch = plain_char(static_cast<char16_t>(u));
            if (is_blank(ch)) {
                if (!out.text.empty() && out.text.back() != u' ') {
                    out.text.push_back(u' ');
                    out.boxes.push_back({});
                }
                continue;
            }
            if (ch < 32) continue;
            std::array<std::int16_t, 4> box{};
            FS_RECTF r{};
            if (FPDFText_GetLooseCharBox(tp, i, &r)) {
                const PdfRect d = space.to_display(PdfRect{r.left, r.bottom, r.right, r.top}).normalized();
                box = {quarter(d.left), quarter(d.bottom), quarter(d.right), quarter(d.top)};
            }
            out.text.push_back(ch);
            out.boxes.push_back(box);
        }
        if (tp != nullptr) FPDFText_ClosePage(tp);
        FPDF_ClosePage(page);
    }
    return out;
}

std::vector<SearchMatch> find_in_page_text(const PageText& page, int page_index, std::string_view query_utf8,
                                           bool match_case, int max_matches) {
    std::vector<SearchMatch> matches;
    auto fold = [&](char16_t ch) {
        return match_case ? ch : static_cast<char16_t>(std::towlower(static_cast<std::wint_t>(ch)));
    };
    std::u16string query;
    for (const auto unit : utf8_to_utf16(query_utf8)) {
        const char16_t ch = plain_char(static_cast<char16_t>(unit));
        if (ch == 0) break;
        if (!is_blank(ch)) query.push_back(fold(ch));
        else if (!query.empty() && query.back() != u' ') query.push_back(u' ');
    }
    while (!query.empty() && query.back() == u' ') query.pop_back();
    if (query.empty()) return matches;

    const auto same = [&](char16_t in_page, char16_t in_query) { return fold(in_page) == in_query; };
    auto from = page.text.begin();
    while (static_cast<int>(matches.size()) < max_matches) {
        const auto hit = std::search(from, page.text.end(), query.begin(), query.end(), same);
        if (hit == page.text.end()) break;
        const auto at = static_cast<std::size_t>(hit - page.text.begin());
        SearchMatch m{};
        m.page_index = page_index;
        m.char_index = static_cast<int>(at);
        m.char_count = static_cast<int>(query.size());
        const std::size_t snip = at > 24 ? at - 24 : 0;
        std::vector<unsigned short> around;
        for (std::size_t k = snip; k < std::min(page.text.size(), at + query.size() + 32); ++k) around.push_back(page.text[k]);
        around.push_back(0);
        m.snippet = utf16_to_utf8(around.data(), around.size());

        // Neighbouring characters share a box; a match that continues on another line gets a second one.
        for (std::size_t k = at; k < at + query.size(); ++k) {
            const auto& b = page.boxes[k];
            if (b[2] <= b[0] || b[3] <= b[1]) continue;
            const PdfRect r{b[0] * 0.25f, b[1] * 0.25f, b[2] * 0.25f, b[3] * 0.25f};
            if (!m.boxes.empty()) {
                auto& last = m.boxes.back();
                const float reach = std::max(r.width(), r.height()) * 1.5f;
                const float gap_x = std::max(r.left - last.right, last.left - r.right);
                const float gap_y = std::max(r.bottom - last.top, last.bottom - r.top);
                const bool same_row = gap_y < -0.5f * std::min(r.height(), last.height()) && gap_x < reach;
                const bool same_column = gap_x < -0.5f * std::min(r.width(), last.width()) && gap_y < reach;
                if (same_row || same_column) {
                    last = PdfRect{std::min(last.left, r.left), std::min(last.bottom, r.bottom),
                                   std::max(last.right, r.right), std::max(last.top, r.top)};
                    continue;
                }
            }
            m.boxes.push_back(r);
        }
        matches.push_back(std::move(m));
        from = hit + static_cast<std::ptrdiff_t>(query.size());
    }
    return matches;
}

std::vector<SearchMatch> PdfDocument::search_text(std::string_view query_utf8,
                                                  bool match_case,
                                                  int max_matches) const {
    std::vector<SearchMatch> matches;
    if (query_utf8.empty()) return matches;
    for (int pi = 0; pi < page_count() && static_cast<int>(matches.size()) < max_matches; ++pi) {
        auto found = find_in_page_text(read_page_text(pi), pi, query_utf8, match_case,
                                       max_matches - static_cast<int>(matches.size()));
        std::move(found.begin(), found.end(), std::back_inserter(matches));
    }
    return matches;
}

std::string PdfDocument::extract_text_in_rect(int page_index, PdfRect pdf_rect) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    if (doc_ == nullptr || page_index < 0 || page_index >= page_count()) {
        return {};
    }
    PdfRect nr = pdf_rect.normalized();
    if (nr.width() < 1.0f || nr.height() < 1.0f) {
        return {};
    }
    FPDF_PAGE page = FPDF_LoadPage(static_cast<FPDF_DOCUMENT>(doc_), page_index);
    if (page == nullptr) {
        return {};
    }
    nr = PageSpace::of(page).to_file(nr).normalized();
    std::string result;
    FPDF_TEXTPAGE tp = FPDFText_LoadPage(page);
    if (tp != nullptr) {
        const int needed = FPDFText_GetBoundedText(tp, nr.left, nr.top, nr.right, nr.bottom, nullptr, 0);
        if (needed > 0) {
            std::vector<unsigned short> buf(static_cast<std::size_t>(needed) + 1, 0);
            const int written = FPDFText_GetBoundedText(tp, nr.left, nr.top, nr.right, nr.bottom, buf.data(), needed);
            if (written > 0) {
                result = utf16_to_utf8(buf.data(), static_cast<std::size_t>(written));
            }
        }
        FPDFText_ClosePage(tp);
    }
    FPDF_ClosePage(page);
    return result;
}

bool PdfDocument::export_page_png(int page_index,
                                  float scale,
                                  int rotation_steps,
                                  const std::vector<MarkupItem>& markups,
                                  const std::filesystem::path& out_png,
                                  std::string* error_out) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    if (doc_ == nullptr || file_bytes_.empty() || page_index < 0 || page_index >= page_count()) {
        if (error_out != nullptr) *error_out = "No valid page open.";
        return false;
    }

    // Apply markups on a clean scratch copy of the page and render directly to BGRA.
    std::vector<std::uint8_t> scratch = file_bytes_;
    FPDF_DOCUMENT tmp_doc = FPDF_LoadMemDocument64(scratch.data(), scratch.size(), nullptr);
    if (tmp_doc == nullptr) {
        if (error_out != nullptr) *error_out = "Failed to load scratch document for PNG export.";
        return false;
    }

    int page_in_tmp = page_index;
    FPDF_PAGE page = isolate_from_unreadable_pages(tmp_doc, page_in_tmp) ? FPDF_LoadPage(tmp_doc, page_in_tmp) : nullptr;
    if (page == nullptr) {
        FPDF_CloseDocument(tmp_doc);
        if (error_out != nullptr) *error_out = "Failed to load page for PNG export.";
        return false;
    }

    remove_saved_markups(tmp_doc, page, page_index, [](const MarkupItem&) { return false; });
    for (const auto& m : markups) {
        if (m.page_index == page_index) {
            burn_markup_into_page(tmp_doc, page, m);
        }
    }
    FPDFPage_GenerateContent(page);

    const int rot = ((rotation_steps % 4) + 4) % 4;
    float pw = static_cast<float>(FPDF_GetPageWidthF(page));
    float ph = static_cast<float>(FPDF_GetPageHeightF(page));
    if (rot == 1 || rot == 3) std::swap(pw, ph);

    float eff_scale = std::clamp(scale, 0.25f, 4.0f);
    const float max_dim = 4096.0f;
    if (pw * eff_scale > max_dim) eff_scale = max_dim / pw;
    if (ph * eff_scale > max_dim) eff_scale = max_dim / ph;

    const int bw = std::max(1, static_cast<int>(std::ceil(pw * eff_scale)));
    const int bh = std::max(1, static_cast<int>(std::ceil(ph * eff_scale)));
    std::vector<std::uint8_t> bgra(static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh) * 4u, 255);

    FPDF_BITMAP bmp = FPDFBitmap_CreateEx(bw, bh, FPDFBitmap_BGRA, bgra.data(), bw * 4);
    bool ok = false;
    if (bmp != nullptr) {
        FPDFBitmap_FillRect(bmp, 0, 0, bw, bh, 0xFFFFFFFFu);
        FPDF_RenderPageBitmap(bmp, page, 0, 0, bw, bh, rot, FPDF_ANNOT);
        FPDFBitmap_Destroy(bmp);
        ok = hb::write_bgra_png(out_png, bw, bh, bgra.data());
    }

    FPDF_ClosePage(page);
    FPDF_CloseDocument(tmp_doc);
    if (!ok && error_out != nullptr) *error_out = "Failed writing PNG file.";
    return ok;
}

bool PdfDocument::save_copy(const std::filesystem::path& out_path,
                            const std::vector<MarkupItem>& markups,
                            std::string* error_out,
                            bool flatten) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    if (doc_ == nullptr || file_bytes_.empty()) {
        if (error_out != nullptr) *error_out = "No document open.";
        return false;
    }

    // Load a clean scratch copy from source bytes so the live viewer doc stays intact.
    std::vector<std::uint8_t> scratch = file_bytes_;
    FPDF_DOCUMENT save_doc = FPDF_LoadMemDocument64(scratch.data(), scratch.size(), nullptr);
    if (save_doc == nullptr) {
        if (error_out != nullptr) *error_out = "Failed to prepare scratch document for saving.";
        return false;
    }

    if (const int bad = flatten ? first_unreadable_page(save_doc) : -1; bad >= 0) {
        FPDF_CloseDocument(save_doc);
        if (error_out != nullptr) {
            *error_out = "Page " + std::to_string(bad + 1) + " of this PDF is damaged, so markups cannot be flattened. A normal save works.";
        }
        return false;
    }

    std::map<int, std::vector<const MarkupItem*>> by_page;
    for (const auto& m : saved_markups_) by_page[m.page_index]; // may need removing even if none are left
    for (const auto& m : markups) by_page[m.page_index].push_back(&m);

    const int pages = FPDF_GetPageCount(save_doc);
    std::vector<MarkupItem> named; // copies given a uid; reserved so pointers stay valid
    named.reserve(markups.size());
    std::vector<CreatedMarkup> created;
    bool ok = true;
    for (auto& [pi, list] : by_page) {
        if (pi < 0 || pi >= pages) {
            continue;
        }
        FPDF_PAGE page = FPDF_LoadPage(save_doc, pi);
        if (page == nullptr) {
            ok = false;
            break;
        }
        // Keep the original annotation of any markup that has not changed, along with whatever other
        // programs attached to it (replies, review status).
        remove_saved_markups(save_doc, page, pi, [&list = list, flatten](const MarkupItem& old) {
            if (flatten) return false;
            const auto it = std::find_if(list.begin(), list.end(),
                                         [&](const MarkupItem* m) { return same_markup(*m, old); });
            if (it == list.end()) return false;
            list.erase(it);
            return true;
        });
        for (const MarkupItem* m : list) {
            if (flatten) {
                burn_markup_into_page(save_doc, page, *m);
                continue;
            }
            if (m->uid.empty()) {
                named.push_back(*m);
                named.back().uid = make_markup_uid();
                m = &named.back();
            }
            if (create_markup_annotation(save_doc, page, *m, created.size())) created.push_back({m, PageSpace::of(page)});
        }
        if (flatten) {
            FPDFPage_GenerateContent(page);
            FPDFPage_Flatten(page, FLAT_PRINT);
            FPDFPage_GenerateContent(page);
        }
        FPDF_ClosePage(page);
    }

    std::vector<std::uint8_t> bytes;
    ok = ok && serialize(save_doc, bytes);
    FPDF_CloseDocument(save_doc);
    if (!ok) {
        if (error_out != nullptr) *error_out = "PDFium failed while writing saved PDF.";
        return false;
    }

    // Without this step the markups are still correct-looking, movable stamps, so failure is not fatal.
    const auto opens_again = [pages](std::vector<std::uint8_t>& file) {
        FPDF_DOCUMENT check = load_scratch(file);
        if (check == nullptr) return false;
        const bool intact = FPDF_GetPageCount(check) == pages;
        FPDF_CloseDocument(check);
        return intact;
    };
    std::vector<std::uint8_t> upgraded = bytes;
    if (upgrade_annotations(upgraded, created) && opens_again(upgraded)) {
        bytes = std::move(upgraded);
    } else if (!opens_again(bytes)) { // it may be about to replace the only good copy
        if (error_out != nullptr) *error_out = "This PDF is damaged and the saved copy could not be opened again, so nothing was written.";
        return false;
    }
    return write_bytes(out_path, bytes, error_out);
}

// A new document whose only page shows `parts`. Returns an FPDF_DOCUMENT, or null.
void* compose_view(const std::vector<ViewPart>& parts, std::string* error_out) {
    auto fail = [&](FPDF_DOCUMENT doc, const char* why) -> void* {
        if (doc != nullptr) FPDF_CloseDocument(doc);
        if (error_out != nullptr) *error_out = why;
        return nullptr;
    };
    if (parts.empty()) return fail(nullptr, "Nothing is in view.");
    FPDF_DOCUMENT out = FPDF_CreateNewDocument();
    if (out == nullptr) return fail(nullptr, "Failed to create the PDF.");
    float max_w = 0.0f, max_h = 0.0f;
    for (std::size_t n = 0; n < parts.size(); ++n) {
        const ViewPart& part = parts[n];
        const PdfRect region = part.region.normalized();
        if (part.doc == nullptr || part.doc->file_bytes_.empty() || region.width() < 1.0f || region.height() < 1.0f) {
            return fail(out, "Nothing is in view.");
        }
        std::vector<std::uint8_t> scratch = part.doc->file_bytes_;
        FPDF_DOCUMENT src = load_scratch(scratch);
        int page_in_src = part.page_index;
        FPDF_PAGE page = src != nullptr && isolate_from_unreadable_pages(src, page_in_src) ? FPDF_LoadPage(src, page_in_src) : nullptr;
        if (page == nullptr) {
            if (src != nullptr) FPDF_CloseDocument(src);
            return fail(out, "Failed to load the sheet.");
        }
        remove_saved_markups(src, page, part.page_index, [](const MarkupItem&) { return false; });
        bool drawn = false;
        if (part.markups != nullptr) {
            for (const auto& m : *part.markups) {
                if (m.page_index != part.page_index) continue;
                burn_markup_into_page(src, page, m);
                drawn = true;
            }
        }
        if (drawn) FPDFPage_GenerateContent(page);
        if (FPDFPage_GetAnnotCount(page) > 0) FPDFPage_Flatten(page, FLAT_NORMALDISPLAY); // notes from other programs

        const PdfRect box = PageSpace::of(page).to_file(region).normalized();
        FPDFPage_SetMediaBox(page, box.left, box.bottom, box.right, box.top);
        FPDFPage_SetCropBox(page, box.left, box.bottom, box.right, box.top);
        FPDFPage_SetRotation(page, ((FPDFPage_GetRotation(page) + part.rotation_steps) % 4 + 4) % 4);
        FPDF_ClosePage(page);

        const std::string number = std::to_string(page_in_src + 1);
        const bool imported = FPDF_ImportPages(out, src, number.c_str(), static_cast<int>(n));
        FPDF_CloseDocument(src);
        if (!imported) return fail(out, "Failed to copy the sheet.");
        const bool sideways = part.rotation_steps % 2 != 0;
        max_w = std::max(max_w, sideways ? region.height() : region.width());
        max_h = std::max(max_h, sideways ? region.width() : region.height());
    }
    if (parts.size() == 1) return out;
    // Equal places, each big enough for the largest part, so nothing is scaled.
    const float total_w = max_w * static_cast<float>(parts.size());
    FPDF_DOCUMENT joined = FPDF_ImportNPagesToOne(out, total_w, max_h, parts.size(), 1);
    if (joined == nullptr) return fail(out, "Failed to put the sheets side by side.");
    FPDF_CloseDocument(out);
    if (FPDF_PAGE page = FPDF_LoadPage(joined, 0)) { // a line between the sheets
        const float line = std::max(1.0f, total_w * 0.002f);
        for (std::size_t n = 1; n < parts.size(); ++n) {
            FPDF_PAGEOBJECT bar = FPDFPageObj_CreateNewRect(max_w * static_cast<float>(n) - line * 0.5f, 0.0f, line, max_h);
            FPDFPageObj_SetFillColor(bar, 110, 110, 110, 255);
            FPDFPath_SetDrawMode(bar, FPDF_FILLMODE_WINDING, 0);
            FPDFPage_InsertObject(page, bar);
        }
        FPDFPage_GenerateContent(page);
        FPDF_ClosePage(page);
    }
    return joined;
}

bool export_view_pdf(const std::vector<ViewPart>& parts, const std::filesystem::path& out_path, std::string* error_out) {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    auto doc = static_cast<FPDF_DOCUMENT>(compose_view(parts, error_out));
    if (doc == nullptr) return false;
    std::vector<std::uint8_t> bytes;
    const bool ok = serialize(doc, bytes);
    FPDF_CloseDocument(doc);
    if (!ok) {
        if (error_out != nullptr) *error_out = "Failed while saving the PDF.";
        return false;
    }
    return write_bytes(out_path, bytes, error_out);
}

PageBitmap render_view(const std::vector<ViewPart>& parts, float scale) {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    PageBitmap out{};
    auto doc = static_cast<FPDF_DOCUMENT>(compose_view(parts, nullptr));
    if (doc == nullptr) return out;
    if (FPDF_PAGE page = FPDF_LoadPage(doc, 0)) {
        const float w = FPDF_GetPageWidthF(page), h = FPDF_GetPageHeightF(page);
        const float s = std::min(scale, PdfDocument::kMaxPagePixels / std::max({w, h, 1.0f}));
        out.width = std::max(1, static_cast<int>(std::round(w * s)));
        out.height = std::max(1, static_cast<int>(std::round(h * s)));
        out.bgra.assign(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4u, 255);
        if (FPDF_BITMAP bmp = FPDFBitmap_CreateEx(out.width, out.height, FPDFBitmap_BGRA, out.bgra.data(), out.width * 4)) {
            FPDFBitmap_FillRect(bmp, 0, 0, out.width, out.height, 0xFFFFFFFFu);
            FPDF_RenderPageBitmap(bmp, page, 0, 0, out.width, out.height, 0, FPDF_ANNOT);
            FPDFBitmap_Destroy(bmp);
        } else {
            out = {};
        }
        FPDF_ClosePage(page);
    }
    FPDF_CloseDocument(doc);
    return out;
}

bool PdfDocument::extract_pages(std::string_view page_range,
                                const std::filesystem::path& out_path,
                                std::string* error_out) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    if (doc_ == nullptr) {
        if (error_out != nullptr) *error_out = "No document open.";
        return false;
    }
    // Read the original bytes: saved markups have been lifted out of the live document.
    std::vector<std::uint8_t> scratch = file_bytes_;
    FPDF_DOCUMENT src = load_scratch(scratch);
    FPDF_DOCUMENT dest = src != nullptr ? FPDF_CreateNewDocument() : nullptr;
    if (dest == nullptr) {
        if (src != nullptr) FPDF_CloseDocument(src);
        if (error_out != nullptr) *error_out = "Failed to create output PDF.";
        return false;
    }
    const std::string range_str(page_range);
    const char* range_cstr = range_str.empty() ? nullptr : range_str.c_str();
    const FPDF_BOOL imp = FPDF_ImportPages(dest, src, range_cstr, 0);
    FPDF_CloseDocument(src);
    if (!imp || FPDF_GetPageCount(dest) <= 0) {
        FPDF_CloseDocument(dest);
        if (error_out != nullptr) *error_out = "Invalid page range or failed to import pages.";
        return false;
    }

    std::vector<std::uint8_t> bytes;
    const bool ok = serialize(dest, bytes);
    FPDF_CloseDocument(dest);
    if (!ok) {
        if (error_out != nullptr) *error_out = "Failed while saving extracted PDF.";
        return false;
    }
    return write_bytes(out_path, bytes, error_out);
}

bool PdfDocument::merge_with_pdf(const std::filesystem::path& append_pdf_path,
                                 const std::filesystem::path& out_path,
                                 std::string* error_out) const {
    std::lock_guard<std::recursive_mutex> pdfium_lock(g_pdfium_mutex);
    if (doc_ == nullptr) {
        if (error_out != nullptr) *error_out = "No document open.";
        return false;
    }
    std::ifstream in(append_pdf_path, std::ios::binary | std::ios::ate);
    if (!in) {
        if (error_out != nullptr) *error_out = "Unable to open PDF to merge.";
        return false;
    }
    const std::streamsize sz = in.tellg();
    if (sz <= 0) {
        if (error_out != nullptr) *error_out = "PDF to merge is empty.";
        return false;
    }
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> other_bytes(static_cast<std::size_t>(sz));
    if (!in.read(reinterpret_cast<char*>(other_bytes.data()), sz)) {
        if (error_out != nullptr) *error_out = "Failed to read PDF to merge.";
        return false;
    }

    FPDF_DOCUMENT other = FPDF_LoadMemDocument64(other_bytes.data(), other_bytes.size(), nullptr);
    if (other == nullptr) {
        if (error_out != nullptr) *error_out = "PDFium failed to load PDF to merge.";
        return false;
    }

    FPDF_DOCUMENT dest = FPDF_CreateNewDocument();
    std::vector<std::uint8_t> scratch = file_bytes_; // original bytes, saved markups included
    FPDF_DOCUMENT src = load_scratch(scratch);
    const int base_pages = src != nullptr ? FPDF_GetPageCount(src) : 0;
    const FPDF_BOOL ok1 = src != nullptr && FPDF_ImportPages(dest, src, nullptr, 0);
    if (src != nullptr) FPDF_CloseDocument(src);
    const FPDF_BOOL ok2 = FPDF_ImportPages(dest, other, nullptr, base_pages);
    FPDF_CloseDocument(other);

    if (!ok1 || !ok2) {
        FPDF_CloseDocument(dest);
        if (error_out != nullptr) *error_out = "Failed importing pages while merging.";
        return false;
    }

    std::vector<std::uint8_t> bytes;
    const bool ok = serialize(dest, bytes);
    FPDF_CloseDocument(dest);
    if (!ok) {
        if (error_out != nullptr) *error_out = "Failed while saving merged PDF.";
        return false;
    }
    return write_bytes(out_path, bytes, error_out);
}

std::vector<std::pair<float, float>> generate_revision_cloud_points(PdfRect rect, float arc_radius) {
    const PdfRect nr = rect.normalized();
    const float w = nr.width();
    const float h = nr.height();
    std::vector<std::pair<float, float>> pts;
    if (w < 2.0f || h < 2.0f) {
        return pts;
    }
    const float r = std::clamp(arc_radius, 4.0f, std::min(w, h) * 0.45f);
    constexpr float kPi = 3.14159265358979323846f;
    constexpr int kSegs = 6;

    auto add_edge = [&](float x0, float y0, float x1, float y1, float nx, float ny) {
        const float edge_len = std::hypot(x1 - x0, y1 - y0);
        const int bumps = std::max(1, static_cast<int>(std::round(edge_len / (r * 1.8f))));
        const float chord = edge_len / static_cast<float>(bumps);
        const float bulge = std::min(r * 0.85f, chord * 0.55f);
        const float ux = (x1 - x0) / edge_len;
        const float uy = (y1 - y0) / edge_len;

        for (int b = 0; b < bumps; ++b) {
            const float bx = x0 + ux * (static_cast<float>(b) * chord + chord * 0.5f);
            const float by = y0 + uy * (static_cast<float>(b) * chord + chord * 0.5f);
            for (int s = 0; s < kSegs; ++s) {
                const float ang = kPi * (1.0f - static_cast<float>(s) / static_cast<float>(kSegs));
                const float lx = std::cos(ang) * (chord * 0.5f);
                const float ly = std::sin(ang) * bulge;
                pts.emplace_back(bx + ux * lx + nx * ly, by + uy * lx + ny * ly);
            }
        }
    };

    // Counter-clockwise perimeter with outward-pointing normals in PDF coords.
    add_edge(nr.left, nr.bottom, nr.right, nr.bottom, 0.0f, -1.0f);
    add_edge(nr.right, nr.bottom, nr.right, nr.top, 1.0f, 0.0f);
    add_edge(nr.right, nr.top, nr.left, nr.top, 0.0f, 1.0f);
    add_edge(nr.left, nr.top, nr.left, nr.bottom, -1.0f, 0.0f);
    return pts;
}

std::pair<float, float> snap_point_ortho(float x0, float y0, float x1, float y1) {
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float dist = std::hypot(dx, dy);
    if (dist < 0.001f) return {x1, y1};
    constexpr float kStep = 3.14159265358979323846f / 4.0f; // 45 degrees
    const float ang = std::round(std::atan2(dy, dx) / kStep) * kStep;
    return {x0 + std::cos(ang) * dist, y0 + std::sin(ang) * dist};
}

std::pair<float, float> compute_polygon_area_perimeter_pts(const std::vector<std::pair<float, float>>& pts) {
    if (pts.size() < 2) return {0.0f, 0.0f};
    double perim = 0.0;
    double area2 = 0.0;
    const std::size_t n = pts.size();
    for (std::size_t i = 0; i < n; ++i) {
        const auto& a = pts[i];
        const auto& b = pts[(i + 1) % n];
        perim += std::hypot(static_cast<double>(b.first - a.first), static_cast<double>(b.second - a.second));
        area2 += static_cast<double>(a.first) * static_cast<double>(b.second) -
                 static_cast<double>(b.first) * static_cast<double>(a.second);
    }
    return {n >= 3 ? static_cast<float>(std::fabs(area2) * 0.5) : 0.0f, static_cast<float>(perim)};
}

std::string format_area_perimeter(float area_pts2, float perim_pts, float pts_per_unit, bool metric) {
    if (pts_per_unit <= 0.0001f) return "0";
    const float area = area_pts2 / (pts_per_unit * pts_per_unit);
    const float perim = perim_pts / pts_per_unit;
    char buf[96];
    if (metric) {
        std::snprintf(buf, sizeof(buf), "%.2f m2 (P: %.2f m)", area, perim);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f sq ft (P: %.1f ft)", area, perim);
    }
    return std::string(buf);
}

std::string format_measurement(float pdf_dist_pts, float pts_per_unit, bool metric) {
    if (pts_per_unit <= 0.0001f) {
        return "0";
    }
    const float units = pdf_dist_pts / pts_per_unit;
    char buf[64];
    if (metric) {
        std::snprintf(buf, sizeof(buf), "%.2f m", units);
        return std::string(buf);
    }
    const float total_inches = units * 12.0f;
    int feet = static_cast<int>(std::floor(total_inches / 12.0f));
    float inches = total_inches - static_cast<float>(feet) * 12.0f;
    if (inches >= 11.95f) {
        feet += 1;
        inches = 0.0f;
    }
    if (std::fabs(inches - std::round(inches)) < 0.05f) {
        std::snprintf(buf, sizeof(buf), "%d'-%d\"", feet, static_cast<int>(std::round(inches)));
    } else {
        std::snprintf(buf, sizeof(buf), "%d'-%.1f\"", feet, inches);
    }
    return std::string(buf);
}

PageBitmap shrink_drawing(const PageBitmap& src, int width, int height) {
    PageBitmap out{};
    if (src.empty() || width < 1 || height < 1 || width > src.width || height > src.height ||
        (width == src.width && height == src.height)) return out;
    out.width = width;
    out.height = height;
    out.bgra.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u);
    auto edge = [](int i, int from, int to) { return static_cast<int>(static_cast<std::int64_t>(i) * from / to); };
    std::uint8_t* to = out.bgra.data();
    for (int y = 0; y < height; ++y) {
        const int y0 = edge(y, src.height, height), y1 = edge(y + 1, src.height, height);
        for (int x = 0; x < width; ++x, to += 4) {
            const int x0 = edge(x, src.width, width), x1 = edge(x + 1, src.width, width);
            // Each source pixel counts once: half the average, half the darkest, so a hairline stays one clear pixel.
            unsigned sum[4] = {0, 0, 0, 0}, darkest[4] = {255, 255, 255, 255};
            for (int sy = y0; sy < y1; ++sy) {
                const std::uint8_t* from = &src.bgra[(static_cast<std::size_t>(sy) * static_cast<std::size_t>(src.width) +
                                                      static_cast<std::size_t>(x0)) * 4u];
                for (int sx = x0; sx < x1; ++sx, from += 4) {
                    for (int c = 0; c < 4; ++c) {
                        sum[c] += from[c];
                        darkest[c] = std::min<unsigned>(darkest[c], from[c]);
                    }
                }
            }
            const unsigned count = static_cast<unsigned>((y1 - y0) * (x1 - x0));
            for (int c = 0; c < 3; ++c) to[c] = static_cast<std::uint8_t>((sum[c] / count + darkest[c]) / 2u);
            to[3] = static_cast<std::uint8_t>(sum[3] / count);
        }
    }
    return out;
}

PageBitmap compute_visual_diff(const PageBitmap& rev_a, const PageBitmap& rev_b) {
    PageBitmap out{};
    if (rev_a.empty() && rev_b.empty()) {
        return out;
    }
    const int w = std::max(rev_a.width, rev_b.width);
    const int h = std::max(rev_a.height, rev_b.height);
    if (w <= 0 || h <= 0) {
        return out;
    }
    out.width = w;
    out.height = h;
    out.bgra.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u, 255);

    auto lum_at = [](const PageBitmap& bmp, int x, int y) -> int {
        if (x < 0 || y < 0 || x >= bmp.width || y >= bmp.height) {
            return 255;
        }
        const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(bmp.width) +
                                 static_cast<std::size_t>(x)) * 4u;
        const int b = bmp.bgra[idx + 0];
        const int g = bmp.bgra[idx + 1];
        const int r = bmp.bgra[idx + 2];
        return (r * 30 + g * 59 + b * 11) / 100;
    };

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int la = lum_at(rev_a, x, y);
            const int lb = lum_at(rev_b, x, y);
            const int diff = la - lb; // >0 means darker in B (added), <0 means darker in A (removed)
            const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(x)) * 4u;
            if (diff < -28) {
                // Present only in Pinned / Rev A -> Red
                out.bgra[idx + 0] = 38;
                out.bgra[idx + 1] = 38;
                out.bgra[idx + 2] = 220;
                out.bgra[idx + 3] = 255;
            } else if (diff > 28) {
                // Present only in Active / Rev B -> Blue
                out.bgra[idx + 0] = 235;
                out.bgra[idx + 1] = 99;
                out.bgra[idx + 2] = 37;
                out.bgra[idx + 3] = 255;
            } else if (la < 235) {
                // Unchanged linework -> muted soft gray so diffs pop out
                const std::uint8_t gray = static_cast<std::uint8_t>(std::min(220, 155 + (la / 4)));
                out.bgra[idx + 0] = gray;
                out.bgra[idx + 1] = gray;
                out.bgra[idx + 2] = gray;
                out.bgra[idx + 3] = 255;
            } else {
                out.bgra[idx + 0] = 255;
                out.bgra[idx + 1] = 255;
                out.bgra[idx + 2] = 255;
                out.bgra[idx + 3] = 255;
            }
        }
    }
    return out;
}

std::filesystem::path bookmarks_sidecar_path(const std::filesystem::path& pdf_path) {
    std::filesystem::path p = pdf_path;
    p += ".hbmarks";
    return p;
}

std::vector<BookmarkItem> load_custom_bookmarks(const std::filesystem::path& pdf_path) {
    std::vector<BookmarkItem> out;
    if (pdf_path.empty()) {
        return out;
    }
    std::ifstream in(bookmarks_sidecar_path(pdf_path), std::ios::binary);
    if (!in) {
        return out;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) {
            continue;
        }
        try {
            BookmarkItem b{};
            b.page_index = std::max(0, std::stoi(line.substr(0, tab)));
            b.title = line.substr(tab + 1);
            b.is_custom = true;
            if (!b.title.empty()) {
                out.push_back(std::move(b));
            }
        } catch (...) {
            continue;
        }
    }
    return out;
}

bool save_custom_bookmarks(const std::filesystem::path& pdf_path,
                           const std::vector<BookmarkItem>& bookmarks) {
    if (pdf_path.empty()) {
        return false;
    }
    const auto sidecar = bookmarks_sidecar_path(pdf_path);
    if (bookmarks.empty()) {
        std::error_code ec;
        std::filesystem::remove(sidecar, ec);
        return true;
    }
    std::ostringstream out;
    for (const auto& b : bookmarks) {
        std::string safe_title = b.title;
        for (char& ch : safe_title) {
            if (ch == '\t' || ch == '\r' || ch == '\n') ch = ' ';
        }
        out << b.page_index << '\t' << safe_title << '\n';
    }
    return hb::write_file_atomic(sidecar, out.view());
}

static std::string pdf_csv_escape(std::string_view s) {
    bool q = false;
    for (char ch : s) if (ch == ',' || ch == '"' || ch == '\n' || ch == '\r') { q = true; break; }
    if (!q) return std::string(s);
    std::string out = "\"";
    for (char ch : s) {
        if (ch == '"') out.push_back('"');
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

// How many pins each named count has, in order of first use.
static std::vector<std::pair<std::string, int>> count_totals(const std::vector<MarkupItem>& markups) {
    std::vector<std::pair<std::string, int>> totals;
    for (const auto& m : markups) {
        if (m.kind != MarkupKind::CountPin) continue;
        const std::string name = m.group.empty() ? "Count 1" : m.group;
        auto it = std::find_if(totals.begin(), totals.end(), [&](const auto& t) { return t.first == name; });
        if (it == totals.end()) it = totals.insert(totals.end(), {name, 0});
        ++it->second;
    }
    return totals;
}

bool export_markups_csv(const std::vector<MarkupItem>& markups,
                        const std::filesystem::path& out_path,
                        const std::vector<BookmarkItem>& bookmarks) {
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    auto sheet_for_page = [&](int page_idx) -> std::string {
        for (const auto& bm : bookmarks) {
            if (bm.page_index == page_idx && !bm.title.empty()) return bm.title;
        }
        return "Page " + std::to_string(page_idx + 1);
    };

    out << "ID,Page,Sheet,Type,TextOrMeasurement,Author,Count\n";
    int measure_count = 0, area_count = 0, count_pins = 0, callouts = 0, comments = 0;
    for (const auto& m : markups) {
        if (m.kind == MarkupKind::MeasureLine) ++measure_count;
        else if (m.kind == MarkupKind::AreaPolygon) ++area_count;
        else if (m.kind == MarkupKind::CountPin) ++count_pins;
        else if (m.kind == MarkupKind::Callout) ++callouts;
        else if (m.kind == MarkupKind::CommentNote) ++comments;
        out << m.id << ','
            << (m.page_index + 1) << ','
            << pdf_csv_escape(sheet_for_page(m.page_index)) << ','
            << pdf_csv_escape(markup_kind_name(m.kind)) << ','
            << pdf_csv_escape(m.text) << ','
            << pdf_csv_escape(m.author) << ','
            << pdf_csv_escape(m.group) << '\n';
    }
    out << "\nSUMMARY,TotalMarkups," << markups.size() << ",,,,\n";
    out << "SUMMARY,Measurements," << measure_count << ",,,,\n";
    out << "SUMMARY,AreaTakeoffs," << area_count << ",,,,\n";
    out << "SUMMARY,CountPins," << count_pins << ",,,,\n";
    for (const auto& [name, n] : count_totals(markups)) {
        out << "SUMMARY," << pdf_csv_escape("Count: " + name) << ',' << n << ",,,,\n";
    }
    out << "SUMMARY,Callouts," << callouts << ",,,,\n";
    out << "SUMMARY,Comments," << comments << ",,,,\n";
    out.flush();
    return static_cast<bool>(out);
}

bool export_markups_markdown(const std::vector<MarkupItem>& markups,
                             std::string_view doc_name,
                             const std::filesystem::path& out_path) {
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "# Markup Log: " << (doc_name.empty() ? "Document" : std::string(doc_name)) << "\n\n";
    out << "| Page | Type | Note / Measurement |\n| ---: | :--- | :--- |\n";
    int counts = 0;
    for (const auto& m : markups) {
        if (m.kind == MarkupKind::CountPin) ++counts;
        std::string txt = m.text;
        for (char& ch : txt) {
            if (ch == '\r' || ch == '\n') ch = ' ';
            else if (ch == '|') ch = '/';
        }
        out << "| " << (m.page_index + 1) << " | " << markup_kind_name(m.kind) << " | "
            << (m.group.empty() ? "" : m.group + " #") << txt << " |\n";
    }
    if (counts > 0) {
        out << "\nTotal Count Pins: " << counts << "\n\n";
        for (const auto& [name, n] : count_totals(markups)) out << "- " << name << ": " << n << "\n";
    }
    out.flush();
    return static_cast<bool>(out);
}

} // namespace hb::pdf
