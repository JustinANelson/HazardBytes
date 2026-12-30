#include "annotations.hpp"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_NO_STDIO
#define STBI_ONLY_PNG
#if defined(__GNUC__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_image.h" // zlib decoder only
#if defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <map>
#include <sstream>
#include <tuple>

namespace hb::pdf::detail {
namespace {

// Private keys. Other editors ignore and normally preserve them.
constexpr const char* kKeyKind = "HBKind";   // markup_kind_name()
constexpr const char* kKeyGeo = "HBGeo";     // markup rect, then annotation /Rect as we wrote it
constexpr const char* kKeyData = "HBData";   // rgba stroke_width font_size
constexpr const char* kKeyGroup = "HBGroup"; // which count a pin belongs to
constexpr const char* kKeyPoints = "HBPts";  // x y x y ...
constexpr const char* kKeyPopup = "HBPopup"; // on a comment's pop-up: the comment's uid
constexpr const char* kKeyIndex = "HBIdx";   // removed again by upgrade_annotations()

constexpr MarkupKind kAllKinds[] = {
    MarkupKind::StampPaste, MarkupKind::CommentNote, MarkupKind::TextBox, MarkupKind::Highlight,
    MarkupKind::BoxRect, MarkupKind::Arrow, MarkupKind::Freehand, MarkupKind::RevisionCloud,
    MarkupKind::MeasureLine, MarkupKind::AreaPolygon, MarkupKind::CountPin, MarkupKind::Callout,
};

FPDF_ANNOTATION_SUBTYPE native_subtype(MarkupKind kind) {
    switch (kind) {
        case MarkupKind::StampPaste: return FPDF_ANNOT_STAMP;
        case MarkupKind::CommentNote: return FPDF_ANNOT_TEXT;
        case MarkupKind::TextBox:
        case MarkupKind::Callout: return FPDF_ANNOT_FREETEXT;
        case MarkupKind::Highlight: return FPDF_ANNOT_HIGHLIGHT;
        case MarkupKind::BoxRect: return FPDF_ANNOT_SQUARE;
        case MarkupKind::Arrow:
        case MarkupKind::MeasureLine: return FPDF_ANNOT_LINE;
        case MarkupKind::Freehand: return FPDF_ANNOT_INK;
        case MarkupKind::RevisionCloud:
        case MarkupKind::AreaPolygon: return FPDF_ANNOT_POLYGON;
        case MarkupKind::CountPin: return FPDF_ANNOT_CIRCLE;
    }
    return FPDF_ANNOT_STAMP;
}

std::string num(float v) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.3f", static_cast<double>(v));
    std::string s(buf);
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    return (s.empty() || s == "-0") ? "0" : s;
}

std::string nums(const std::vector<float>& values) {
    std::string out;
    for (const float v : values) {
        if (!out.empty()) out.push_back(' ');
        out += num(v);
    }
    return out;
}

std::vector<float> flat_points(const std::vector<std::pair<float, float>>& pts) {
    std::vector<float> out;
    out.reserve(pts.size() * 2);
    for (const auto& [x, y] : pts) {
        out.push_back(x);
        out.push_back(y);
    }
    return out;
}

std::vector<float> parse_nums(const std::string& s) {
    std::vector<float> out;
    const char* p = s.c_str();
    while (true) {
        char* end = nullptr;
        const float v = std::strtof(p, &end);
        if (end == p) break;
        out.push_back(v);
        p = end;
    }
    return out;
}

void set_string(FPDF_ANNOTATION annot, const char* key, std::string_view value) {
    const auto w = utf8_to_utf16(value);
    FPDFAnnot_SetStringValue(annot, key, w.data());
}

std::string get_string(FPDF_ANNOTATION annot, const char* key) {
    const unsigned long bytes = FPDFAnnot_GetStringValue(annot, key, nullptr, 0);
    if (bytes <= 2) return {};
    std::vector<FPDF_WCHAR> buf(bytes / 2 + 1, 0);
    FPDFAnnot_GetStringValue(annot, key, buf.data(), bytes);
    return utf16_to_utf8(buf.data(), buf.size());
}

std::string pdf_date_now() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "D:%Y%m%d%H%M%SZ", &utc);
    return buf;
}

std::string color_ops(const MarkupItem& m) {
    unsigned int r = 0, g = 0, b = 0, a = 0;
    unpack_rgba(m.color_rgba, r, g, b, a);
    return nums({static_cast<float>(r) / 255.0f, static_cast<float>(g) / 255.0f, static_cast<float>(b) / 255.0f});
}

float effective_font_size(const MarkupItem& m) {
    return m.kind == MarkupKind::TextBox ? m.font_size : std::max(10.0f, m.font_size);
}

bool is_text_kind(MarkupKind kind) { return kind == MarkupKind::TextBox || kind == MarkupKind::Callout; }

// Style used by editors that rebuild the text from /DS and /RC rather than /DA.
std::string text_style(const MarkupItem& m) {
    char color[8];
    std::snprintf(color, sizeof(color), "#%06X", static_cast<unsigned int>(m.color_rgba >> 8));
    return "font-size:" + num(effective_font_size(m)) + "pt;font-family:Helvetica;text-align:left;color:" + color;
}

std::string rich_text(const MarkupItem& m) {
    std::string out = "<?xml version=\"1.0\"?><body xmlns=\"http://www.w3.org/1999/xhtml\" "
                      "xmlns:xfa=\"http://www.xfa.org/schema/xfa-data/1.0/\" xfa:APIVersion=\"Acrobat:11.0.0\" "
                      "xfa:spec=\"2.0.2\" style=\"" + text_style(m) + "\">";
    std::istringstream lines(m.text);
    std::string line;
    while (std::getline(lines, line)) {
        out += "<p><span style=\"" + text_style(m) + "\">";
        for (const char c : line) {
            if (c == '&') out += "&amp;";
            else if (c == '<') out += "&lt;";
            else if (c == '>') out += "&gt;";
            else out.push_back(c);
        }
        out += "</span></p>";
    }
    return out + "</body>";
}

// Plain text of an /RC value, one line per paragraph.
std::string rich_text_to_plain(std::string_view rc) {
    std::string out;
    bool first_paragraph = true;
    for (std::size_t i = 0; i < rc.size();) {
        if (rc[i] == '<') {
            const std::size_t end = rc.find('>', i);
            if (end == std::string_view::npos) break;
            const std::string_view tag = rc.substr(i + 1, end - i - 1);
            const std::string_view name = tag.substr(0, tag.find_first_of(" /\t\r\n"));
            if (name == "p") {
                if (!first_paragraph) out.push_back('\n');
                first_paragraph = false;
            } else if (name == "br") {
                out.push_back('\n');
            }
            i = end + 1;
        } else if (rc[i] == '&') {
            static constexpr std::pair<std::string_view, char> kEntities[] = {
                {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}, {"&#39;", '\''}};
            const auto* e = std::find_if(std::begin(kEntities), std::end(kEntities),
                                         [&](const auto& x) { return rc.substr(i, x.first.size()) == x.first; });
            out.push_back(e != std::end(kEntities) ? e->second : '&');
            i += e != std::end(kEntities) ? e->first.size() : 1;
        } else {
            if (rc[i] != '\r' && rc[i] != '\n') out.push_back(rc[i]);
            ++i;
        }
    }
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

// Line breaks become LF, and the non-breaking spaces some editors insert become ordinary ones.
std::string normalize_text(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\xC2' && i + 1 < s.size() && s[i + 1] == '\xA0') {
            out.push_back(' ');
            ++i;
        } else if (s[i] != '\r') {
            out.push_back(s[i]);
        } else if (i + 1 >= s.size() || s[i + 1] != '\n') {
            out.push_back('\n');
        }
    }
    return out;
}

std::string without_spaces(std::string s) {
    s.erase(std::remove_if(s.begin(), s.end(), [](char c) { return c == ' ' || c == '\n' || c == '\t'; }), s.end());
    return s;
}

// ---------------------------------------------------------------------------------------------
// Minimal PDF syntax reader. Only ever used on files PDFium has just written.
// ---------------------------------------------------------------------------------------------

bool is_space(char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == '\0'; }
bool is_delim(char c) { return std::strchr("()<>[]{}/%", c) != nullptr && c != '\0'; }

struct Entry {
    std::string key; // without the slash
    std::string_view value;
};

class Reader {
public:
    Reader(std::string_view data, std::size_t pos) : d_(data), p_(pos) {}

    std::size_t pos() const { return p_; }

    void skip_space() {
        while (p_ < d_.size()) {
            if (is_space(d_[p_])) {
                ++p_;
            } else if (d_[p_] == '%') {
                while (p_ < d_.size() && d_[p_] != '\n' && d_[p_] != '\r') ++p_;
            } else {
                break;
            }
        }
    }

    bool literal(std::string_view word) {
        skip_space();
        if (d_.substr(p_, word.size()) != word) return false;
        p_ += word.size();
        return true;
    }

    bool integer(std::size_t& out) {
        skip_space();
        const std::size_t start = p_;
        out = 0;
        while (p_ < d_.size() && d_[p_] >= '0' && d_[p_] <= '9' && p_ - start < 18) {
            out = out * 10 + static_cast<std::size_t>(d_[p_++] - '0');
        }
        return p_ > start;
    }

    bool dict(std::vector<Entry>& out, int depth = 0) {
        if (!literal("<<")) return false;
        while (true) {
            skip_space();
            if (d_.substr(p_, 2) == ">>") {
                p_ += 2;
                return true;
            }
            if (p_ >= d_.size() || d_[p_] != '/') return false;
            const std::size_t ks = ++p_;
            regular();
            Entry e{std::string(d_.substr(ks, p_ - ks)), {}};
            skip_space();
            const std::size_t vs = p_;
            if (!value(depth + 1)) return false;
            e.value = d_.substr(vs, p_ - vs);
            out.push_back(std::move(e));
        }
    }

private:
    void regular() {
        while (p_ < d_.size() && !is_space(d_[p_]) && !is_delim(d_[p_])) ++p_;
    }

    bool value(int depth) {
        skip_space();
        if (p_ >= d_.size() || depth > 32) return false;
        const char c = d_[p_];
        if (c == '/') {
            ++p_;
            regular();
            return true;
        }
        if (c == '(') {
            int nest = 0;
            for (; p_ < d_.size(); ++p_) {
                if (d_[p_] == '\\') ++p_;
                else if (d_[p_] == '(') ++nest;
                else if (d_[p_] == ')' && --nest == 0) {
                    ++p_;
                    return true;
                }
            }
            return false;
        }
        if (c == '<') {
            if (d_.substr(p_, 2) == "<<") {
                std::vector<Entry> ignored;
                return dict(ignored, depth);
            }
            const std::size_t end = d_.find('>', p_);
            if (end == std::string_view::npos) return false;
            p_ = end + 1;
            return true;
        }
        if (c == '[') {
            ++p_;
            while (true) {
                skip_space();
                if (p_ < d_.size() && d_[p_] == ']') {
                    ++p_;
                    return true;
                }
                if (!value(depth + 1)) return false;
            }
        }
        if (is_delim(c)) return false;
        const std::size_t start = p_;
        regular();
        if (p_ == start) return false;
        // "12 0 R" is one value.
        const std::size_t after = p_;
        std::size_t a = 0, b = 0;
        Reader look(d_, start);
        if (look.integer(a) && look.integer(b)) {
            look.skip_space();
            const std::size_t r = look.pos();
            if (r < d_.size() && d_[r] == 'R' && (r + 1 >= d_.size() || is_space(d_[r + 1]) || is_delim(d_[r + 1]))) {
                p_ = r + 1;
                return true;
            }
        }
        p_ = after;
        return true;
    }

    std::string_view d_;
    std::size_t p_;
};

const Entry* find_entry(const std::vector<Entry>& entries, std::string_view key) {
    for (const auto& e : entries) {
        if (e.key == key) return &e;
    }
    return nullptr;
}

// Standard dictionary entries that turn a stamp into the right kind of annotation.
std::map<std::string, std::string> native_entries(const CreatedMarkup& created, const PdfRect& ar) {
    std::map<std::string, std::string> e;
    const MarkupItem& shown = *created.item;
    const MarkupItem m = created.space.to_file(shown);
    if (is_text_kind(m.kind) && created.space.rotation != 0) e["Rotate"] = std::to_string(created.space.rotation);
    const PdfRect nr = m.rect.normalized();
    const std::string border = "<</W " + num(m.stroke_width) + "/S/S>>";
    auto quad_corners = [&]() {
        return nums({nr.left, nr.bottom, nr.right, nr.bottom, nr.right, nr.top, nr.left, nr.top});
    };
    switch (m.kind) {
        case MarkupKind::StampPaste:
            break;
        case MarkupKind::CommentNote:
            e["Name"] = "/Comment";
            break;
        case MarkupKind::TextBox:
            e["Subtype"] = "/FreeText";
            e["Q"] = "0";
            e["BS"] = "<</W 0/S/S>>";
            break;
        case MarkupKind::Callout: {
            e["Subtype"] = "/FreeText";
            e["IT"] = "/FreeTextCallout";
            e["Q"] = "0";
            e["CL"] = "[" + nums({m.rect.left, m.rect.bottom, m.rect.right, m.rect.top}) + "]";
            e["LE"] = "/OpenArrow";
            e["BS"] = border;
            // Text sits up and to the right of the tail; /RD is that box's inset from /Rect.
            const float fsz = effective_font_size(m);
            const PdfRect outer = created.space.to_display(ar).normalized();
            const float bottom = std::clamp(shown.rect.top - fsz * 0.25f, outer.bottom, outer.top);
            const float left = std::clamp(shown.rect.right + 2.0f, outer.left, outer.right);
            const float top = std::clamp(bottom + fsz * 1.5f, outer.bottom, outer.top);
            const PdfRect box = created.space.to_file(PdfRect{left, bottom, outer.right, top}).normalized();
            e["RD"] = "[" + nums({box.left - ar.left, ar.top - box.top, ar.right - box.right, box.bottom - ar.bottom}) + "]";
            break;
        }
        case MarkupKind::Highlight:
            e["Subtype"] = "/Highlight";
            {
                // Upper-left, upper-right, lower-left, lower-right as displayed.
                const PdfRect s = shown.rect.normalized();
                const auto ul = created.space.to_file(s.left, s.top), ur = created.space.to_file(s.right, s.top);
                const auto ll = created.space.to_file(s.left, s.bottom), lr = created.space.to_file(s.right, s.bottom);
                e["QuadPoints"] = "[" + nums(flat_points({ul, ur, ll, lr})) + "]";
            }
            e["CA"] = "0.376";
            break;
        case MarkupKind::BoxRect:
            e["Subtype"] = "/Square";
            e["BS"] = border;
            break;
        case MarkupKind::Arrow:
            e["Subtype"] = "/Line";
            e["IT"] = "/LineArrow";
            e["L"] = "[" + nums({m.rect.left, m.rect.bottom, m.rect.right, m.rect.top}) + "]";
            e["LE"] = "[/None/OpenArrow]";
            e["BS"] = border;
            break;
        case MarkupKind::MeasureLine:
            e["Subtype"] = "/Line";
            e["IT"] = "/LineDimension";
            e["L"] = "[" + nums({m.rect.left, m.rect.bottom, m.rect.right, m.rect.top}) + "]";
            e["LE"] = "[/Butt/Butt]";
            e["Cap"] = "true";
            e["BS"] = border;
            break;
        case MarkupKind::Freehand:
            e["Subtype"] = "/Ink";
            e["InkList"] = "[[" + nums(flat_points(m.points)) + "]]";
            e["BS"] = border;
            break;
        case MarkupKind::RevisionCloud:
            e["Subtype"] = "/Polygon";
            e["IT"] = "/PolygonCloud";
            e["Vertices"] = "[" + quad_corners() + "]";
            e["BE"] = "<</S/C/I 1>>";
            e["BS"] = border;
            break;
        case MarkupKind::AreaPolygon:
            e["Subtype"] = "/Polygon";
            e["IT"] = "/PolygonDimension";
            e["Vertices"] = "[" + nums(flat_points(m.points)) + "]";
            e["BS"] = border;
            break;
        case MarkupKind::CountPin:
            e["Subtype"] = "/Circle";
            e["IC"] = "[" + color_ops(m) + "]";
            e["BS"] = "<</W 1.2/S/S>>";
            break;
    }
    return e;
}

std::uint32_t with_rgb(std::uint32_t rgba, unsigned int r, unsigned int g, unsigned int b) {
    return (r << 24) | (g << 16) | (b << 8) | (rgba & 0xFFu);
}

// The appearance shows the current colour even when another editor has recoloured the markup.
bool appearance_color(FPDF_ANNOTATION annot, MarkupKind kind, unsigned int& r, unsigned int& g, unsigned int& b) {
    const bool by_fill = kind == MarkupKind::Highlight || kind == MarkupKind::CountPin;
    const int count = FPDFAnnot_GetObjectCount(annot);
    // A comment's appearance is just the other program's icon.
    if (kind == MarkupKind::CommentNote && count > 0) return false;
    for (int i = 0; i < count; ++i) {
        FPDF_PAGEOBJECT obj = FPDFAnnot_GetObject(annot, i);
        if (obj == nullptr) continue;
        const int type = FPDFPageObj_GetType(obj);
        unsigned int a = 0;
        if (type == FPDF_PAGEOBJ_PATH) {
            if (is_text_kind(kind)) continue; // box outline or leader
            return by_fill ? FPDFPageObj_GetFillColor(obj, &r, &g, &b, &a) != 0
                           : FPDFPageObj_GetStrokeColor(obj, &r, &g, &b, &a) != 0;
        }
        if (type == FPDF_PAGEOBJ_TEXT) return FPDFPageObj_GetFillColor(obj, &r, &g, &b, &a) != 0;
    }
    unsigned int a = 0;
    return count <= 0 && FPDFAnnot_GetColor(annot, FPDFANNOT_COLORTYPE_Color, &r, &g, &b, &a) != 0;
}

bool read_stamp_bitmap(FPDF_ANNOTATION annot, PageBitmap& out) {
    const int count = FPDFAnnot_GetObjectCount(annot);
    for (int i = 0; i < count; ++i) {
        FPDF_PAGEOBJECT obj = FPDFAnnot_GetObject(annot, i);
        if (obj == nullptr || FPDFPageObj_GetType(obj) != FPDF_PAGEOBJ_IMAGE) continue;
        FPDF_BITMAP bmp = FPDFImageObj_GetBitmap(obj);
        if (bmp == nullptr) return false;
        const int w = FPDFBitmap_GetWidth(bmp);
        const int h = FPDFBitmap_GetHeight(bmp);
        const int stride = FPDFBitmap_GetStride(bmp);
        const int fmt = FPDFBitmap_GetFormat(bmp);
        const auto* src = static_cast<const std::uint8_t*>(FPDFBitmap_GetBuffer(bmp));
        const int bpp = fmt == FPDFBitmap_Gray ? 1 : (fmt == FPDFBitmap_BGR ? 3 : 4);
        const bool ok = src != nullptr && w > 0 && h > 0 && fmt != FPDFBitmap_Unknown;
        if (ok) {
            out.width = w;
            out.height = h;
            out.bgra.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
            for (int y = 0; y < h; ++y) {
                const std::uint8_t* s = src + static_cast<std::ptrdiff_t>(y) * stride;
                std::uint8_t* d = out.bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u;
                for (int x = 0; x < w; ++x, s += bpp, d += 4) {
                    d[0] = s[0];
                    d[1] = bpp == 1 ? s[0] : s[1];
                    d[2] = bpp == 1 ? s[0] : s[2];
                    d[3] = fmt == FPDFBitmap_BGRA ? s[3] : 255;
                }
            }
        }
        FPDFBitmap_Destroy(bmp);
        return ok;
    }
    return false;
}

} // namespace

PageSpace PageSpace::of(FPDF_PAGE page) {
    PageSpace s;
    FS_RECTF box{0.0f, 792.0f, 612.0f, 0.0f};
    FPDF_GetPageBoundingBox(page, &box);
    const float top = std::max(box.top, box.bottom), bottom = std::min(box.top, box.bottom);
    switch (((FPDFPage_GetRotation(page) % 4) + 4) % 4) {
        case 1: s = PageSpace{0, 1, -1, 0, box.right, bottom, 90}; break;
        case 2: s = PageSpace{-1, 0, 0, -1, box.right, top, 180}; break;
        case 3: s = PageSpace{0, -1, 1, 0, box.left, top, 270}; break;
        default: s = PageSpace{1, 0, 0, 1, box.left, bottom, 0}; break;
    }
    return s;
}

PdfRect PageSpace::to_file(const PdfRect& r) const {
    const auto p = to_file(r.left, r.bottom), q = to_file(r.right, r.top);
    return PdfRect{p.first, p.second, q.first, q.second};
}

PdfRect PageSpace::to_display(const PdfRect& r) const {
    const auto p = to_display(r.left, r.bottom), q = to_display(r.right, r.top);
    return PdfRect{p.first, p.second, q.first, q.second};
}

MarkupItem PageSpace::to_file(const MarkupItem& m) const {
    MarkupItem out = m;
    out.rect = to_file(m.rect);
    for (auto& p : out.points) p = to_file(p.first, p.second);
    return out;
}

bool create_markup_annotation(FPDF_DOCUMENT doc, FPDF_PAGE page, const MarkupItem& shown, std::size_t index) {
    const PageSpace space = PageSpace::of(page);
    const MarkupItem m = space.to_file(shown);
    const PdfRect nr = m.rect.normalized();
    std::vector<FPDF_PAGEOBJECT> objects;
    PdfRect ar{};

    if (m.kind == MarkupKind::CommentNote) {
        const PdfRect s = shown.rect.normalized();
        ar = space.to_file(PdfRect{s.left, s.top - 20.0f, s.left + 20.0f, s.top}).normalized();
    } else {
        build_markup_objects(doc, page, shown, [&](FPDF_PAGEOBJECT obj) { objects.push_back(obj); });
        if (objects.empty()) return false;
        constexpr float kInf = std::numeric_limits<float>::max();
        PdfRect bounds{kInf, kInf, -kInf, -kInf};
        for (FPDF_PAGEOBJECT obj : objects) {
            // Also needed on upright pages: PDFium only works out a new path's bounds here.
            FPDFPageObj_Transform(obj, space.a, space.b, space.c, space.d, space.e, space.f);
            float l = 0, b = 0, r = 0, t = 0;
            if (!FPDFPageObj_GetBounds(obj, &l, &b, &r, &t)) continue;
            bounds.left = std::min(bounds.left, l);
            bounds.bottom = std::min(bounds.bottom, b);
            bounds.right = std::max(bounds.right, r);
            bounds.top = std::max(bounds.top, t);
        }
        if (bounds.right < bounds.left) bounds = nr;
        if (m.kind == MarkupKind::StampPaste || m.kind == MarkupKind::Highlight) {
            ar = nr;
        } else if (m.kind == MarkupKind::BoxRect) {
            // /Square draws its border inside /Rect, so /Rect is the outer edge of the line.
            const float half = m.stroke_width * 0.5f;
            ar = PdfRect{nr.left - half, nr.bottom - half, nr.right + half, nr.top + half};
        } else {
            const float pad = 1.0f + m.stroke_width;
            ar = PdfRect{bounds.left - pad, bounds.bottom - pad, bounds.right + pad, bounds.top + pad};
        }
    }

    const bool is_comment = m.kind == MarkupKind::CommentNote;
    FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(page, is_comment ? FPDF_ANNOT_TEXT : FPDF_ANNOT_STAMP);
    if (annot == nullptr) {
        for (FPDF_PAGEOBJECT obj : objects) FPDFPageObj_Destroy(obj);
        return false;
    }

    // Colour and rectangle must come before the appearance.
    const FS_RECTF rect{ar.left, ar.top, ar.right, ar.bottom};
    FPDFAnnot_SetRect(annot, &rect);
    FPDFAnnot_SetFlags(annot, FPDF_ANNOT_FLAG_PRINT);
    unsigned int r = 0, g = 0, b = 0, a = 0;
    unpack_rgba(m.color_rgba, r, g, b, a);
    if (is_text_kind(m.kind)) {
        // For FreeText, /C is the background; the text colour lives in /DA.
        set_string(annot, "DA", "/Helv " + num(effective_font_size(m)) + " Tf " + color_ops(m) + " rg");
        set_string(annot, "DS", text_style(m));
        set_string(annot, "RC", rich_text(m));
    } else if (m.kind != MarkupKind::StampPaste) {
        FPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_Color, r, g, b, 255);
    }

    set_string(annot, "NM", m.uid);
    set_string(annot, "M", pdf_date_now());
    set_string(annot, "Subj", markup_kind_name(m.kind));
    if (!m.text.empty()) set_string(annot, "Contents", m.text);
    if (!m.author.empty()) set_string(annot, "T", m.author);

    set_string(annot, kKeyKind, markup_kind_name(m.kind));
    set_string(annot, kKeyGeo, nums({m.rect.left, m.rect.bottom, m.rect.right, m.rect.top,
                                     ar.left, ar.bottom, ar.right, ar.top}));
    set_string(annot, kKeyData, std::to_string(m.color_rgba) + " " + num(m.stroke_width) + " " + num(m.font_size));
    if (!m.group.empty()) set_string(annot, kKeyGroup, m.group);
    if (!m.points.empty()) set_string(annot, kKeyPoints, nums(flat_points(m.points)));
    set_string(annot, kKeyIndex, std::to_string(index));

    bool ok = true;
    for (FPDF_PAGEOBJECT obj : objects) {
        if (!FPDFAnnot_AppendObject(annot, obj)) {
            FPDFPageObj_Destroy(obj);
            ok = false;
        }
    }
    FPDFPage_CloseAnnot(annot);

    // Some editors (PDFgear, for one) only let people edit a comment through its pop-up window.
    // upgrade_annotations() links the two, which it cannot do in encrypted files.
    if (is_comment && FPDF_GetSecurityHandlerRevision(doc) < 0) {
        if (FPDF_ANNOTATION popup = FPDFPage_CreateAnnot(page, FPDF_ANNOT_POPUP); popup != nullptr) {
            constexpr float kWidth = 180.0f, kHeight = 120.0f;
            FS_RECTF box{0.0f, 792.0f, 612.0f, 0.0f};
            FPDF_GetPageBoundingBox(page, &box);
            const float left = std::max(box.left, std::min(ar.right + 10.0f, box.right - kWidth));
            const float top = std::min(box.top, std::max(ar.top, box.bottom + kHeight));
            const FS_RECTF pr{left, top, left + kWidth, top - kHeight};
            FPDFAnnot_SetRect(popup, &pr);
            FPDFAnnot_SetFlags(popup, FPDF_ANNOT_FLAG_PRINT | FPDF_ANNOT_FLAG_NOZOOM | FPDF_ANNOT_FLAG_NOROTATE);
            set_string(popup, kKeyPopup, m.uid);
            set_string(popup, kKeyIndex, std::to_string(index));
            FPDFPage_CloseAnnot(popup);
        }
    }
    return ok;
}

void remove_annotation_with_popup(FPDF_PAGE page, int& index) {
    int popup_index = -1;
    if (FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, index); annot != nullptr) {
        if (FPDF_ANNOTATION popup = FPDFAnnot_GetLinkedAnnot(annot, "Popup"); popup != nullptr) {
            popup_index = FPDFPage_GetAnnotIndex(page, popup);
            FPDFPage_CloseAnnot(popup);
        }
        FPDFPage_CloseAnnot(annot);
    }
    FPDFPage_RemoveAnnot(page, index);
    if (popup_index < 0 || popup_index == index) return;
    FPDFPage_RemoveAnnot(page, popup_index > index ? popup_index - 1 : popup_index);
    if (popup_index < index) --index;
}

bool upgrade_annotations(std::vector<std::uint8_t>& pdf, const std::vector<CreatedMarkup>& items) {
    if (items.empty()) return true;
    const std::string_view data(reinterpret_cast<const char*>(pdf.data()), pdf.size());

    const std::size_t sx = data.rfind("startxref");
    if (sx == std::string_view::npos) return false;
    std::size_t xref_pos = 0;
    Reader sxr(data, sx + 9);
    if (!sxr.integer(xref_pos) || xref_pos >= data.size()) return false;

    Reader r(data, xref_pos);
    if (!r.literal("xref")) return false; // cross-reference stream
    std::vector<std::pair<std::size_t, std::size_t>> objects; // number, offset
    while (true) {
        std::size_t first = 0, count = 0;
        r.skip_space();
        if (r.literal("trailer")) break;
        if (!r.integer(first) || !r.integer(count)) return false;
        for (std::size_t i = 0; i < count; ++i) {
            std::size_t offset = 0, gen = 0;
            if (!r.integer(offset) || !r.integer(gen)) return false;
            if (r.literal("n")) objects.emplace_back(first + i, offset);
            else if (!r.literal("f")) return false;
        }
    }
    std::vector<Entry> trailer;
    if (!r.dict(trailer) || find_entry(trailer, "Root") == nullptr || find_entry(trailer, "Size") == nullptr ||
        find_entry(trailer, "Encrypt") != nullptr || find_entry(trailer, "XRefStm") != nullptr) {
        return false;
    }

    struct Pending {
        std::size_t number = 0, gen = 0, item = 0;
        bool popup = false;
        std::vector<Entry> dict;
    };
    std::vector<Pending> pending;
    std::map<std::size_t, std::size_t> note_number, popup_number; // item -> object number
    for (const auto& [number, offset] : objects) {
        if (offset >= data.size()) return false;
        Reader o(data, offset);
        std::size_t n = 0;
        Pending pd{};
        pd.number = number;
        if (!o.integer(n) || !o.integer(pd.gen) || !o.literal("obj")) return false;
        if (n != number || !o.dict(pd.dict)) continue; // not a dictionary object
        const Entry* idx = find_entry(pd.dict, kKeyIndex);
        if (idx == nullptr || idx->value.size() < 3) continue;
        Reader iv(idx->value, 1);
        if (!iv.integer(pd.item) || pd.item >= items.size()) return false;
        pd.popup = find_entry(pd.dict, kKeyPopup) != nullptr;
        (pd.popup ? popup_number : note_number)[pd.item] = number;
        pending.push_back(std::move(pd));
    }
    if (note_number.size() != items.size()) return false;

    std::string update = "\n";
    std::string table = "xref\n";
    for (const auto& pd : pending) {
        std::map<std::string, std::string> native;
        if (pd.popup) {
            native["Parent"] = std::to_string(note_number[pd.item]) + " 0 R";
            native["Open"] = "false";
        } else {
            const Entry* rect = find_entry(pd.dict, "Rect");
            if (rect == nullptr || rect->value.size() < 2) return false;
            const auto rv = parse_nums(std::string(rect->value.substr(1, rect->value.size() - 2)));
            if (rv.size() != 4) return false;
            native = native_entries(items[pd.item], PdfRect{rv[0], rv[1], rv[2], rv[3]}.normalized());
            if (const auto it = popup_number.find(pd.item); it != popup_number.end()) {
                native["Popup"] = std::to_string(it->second) + " 0 R";
            }
        }
        char row[32];
        std::snprintf(row, sizeof(row), "%010llu %05llu n \n",
                      static_cast<unsigned long long>(data.size() + update.size()),
                      static_cast<unsigned long long>(pd.gen));
        table += std::to_string(pd.number) + " 1\n" + row;
        update += std::to_string(pd.number) + " " + std::to_string(pd.gen) + " obj\n<<";
        for (const auto& e : pd.dict) {
            if (e.key == kKeyIndex || native.count(e.key) != 0) continue;
            update += "/" + e.key + " ";
            update += e.value;
        }
        for (const auto& [key, value] : native) update += "/" + key + " " + value;
        update += ">>\nendobj\n";
    }

    const std::size_t new_xref = data.size() + update.size();
    update += table + "trailer\n<<";
    for (const auto& e : trailer) {
        if (e.key == "Prev") continue;
        update += "/" + e.key + " ";
        update += e.value;
    }
    update += "/Prev " + std::to_string(xref_pos) + ">>\nstartxref\n" + std::to_string(new_xref) + "\n%%EOF\n";
    pdf.insert(pdf.end(), update.begin(), update.end());
    return true;
}

bool read_markup_annotation(FPDF_DOCUMENT, FPDF_PAGE page, FPDF_ANNOTATION annot, int page_index, MarkupItem& out) {
    const std::string kind_name = get_string(annot, kKeyKind);
    if (kind_name.empty()) return false;
    const auto* kind = std::find_if(std::begin(kAllKinds), std::end(kAllKinds),
                                    [&](MarkupKind k) { return kind_name == markup_kind_name(k); });
    if (kind == std::end(kAllKinds)) return false; // written by a newer version

    MarkupItem m{};
    m.kind = *kind;
    m.page_index = page_index;

    const auto subtype = FPDFAnnot_GetSubtype(annot);
    const bool native = subtype == native_subtype(m.kind);
    if (!native && subtype != FPDF_ANNOT_STAMP) return false;

    const PageSpace space = PageSpace::of(page);
    auto geo = parse_nums(get_string(annot, kKeyGeo));
    std::istringstream data(get_string(annot, kKeyData));
    if (geo.size() != 8 || !(data >> m.color_rgba >> m.stroke_width >> m.font_size)) return false;
    FS_RECTF now{};
    if (!FPDFAnnot_GetRect(annot, &now)) return false;

    // If another editor moved or resized the annotation, carry the same change over to the markup.
    const PdfRect was = space.to_display(PdfRect{geo[4], geo[5], geo[6], geo[7]}).normalized();
    const PdfRect cur = space.to_display(PdfRect{now.left, now.bottom, now.right, now.top}).normalized();
    const PdfRect saved = space.to_display(PdfRect{geo[0], geo[1], geo[2], geo[3]});
    geo = {saved.left, saved.bottom, saved.right, saved.top};
    auto map_axis = [](float v, float was0, float was1, float cur0, float cur1) {
        const float was_len = was1 - was0, cur_len = cur1 - cur0;
        if (std::fabs(cur0 - was0) < 0.01f && std::fabs(cur1 - was1) < 0.01f) return v;
        if (was_len < 0.01f || std::fabs(cur_len - was_len) < 0.05f) return v + (cur0 - was0);
        return cur0 + (v - was0) * cur_len / was_len;
    };
    auto map_x = [&](float x) { return map_axis(x, was.left, was.right, cur.left, cur.right); };
    auto map_y = [&](float y) { return map_axis(y, was.bottom, was.top, cur.bottom, cur.top); };
    m.rect = PdfRect{map_x(geo[0]), map_y(geo[1]), map_x(geo[2]), map_y(geo[3])};
    if (m.kind == MarkupKind::TextBox) {
        // Resizing a text box must not stretch the empty space around the text.
        const bool resized = std::fabs(cur.width() - was.width()) > 0.05f || std::fabs(cur.height() - was.height()) > 0.05f;
        if (resized) {
            m.rect = PdfRect{geo[0] + cur.left - was.left, cur.bottom, cur.right, geo[3] + cur.top - was.top};
        }
    }
    const auto saved_pts = parse_nums(get_string(annot, kKeyPoints));
    for (std::size_t i = 0; i + 1 < saved_pts.size(); i += 2) {
        const auto [px, py] = space.to_display(saved_pts[i], saved_pts[i + 1]);
        m.points.emplace_back(map_x(px), map_y(py));
    }

    // Prefer the standard geometry, which reflects edits to individual points.
    if (native && subtype == FPDF_ANNOT_LINE) {
        FS_POINTF a{}, b{};
        if (!FPDFAnnot_GetLine(annot, &a, &b)) return false;
        m.rect = space.to_display(PdfRect{a.x, a.y, b.x, b.y});
    } else if (native && subtype == FPDF_ANNOT_POLYGON) {
        const unsigned long n = FPDFAnnot_GetVertices(annot, nullptr, 0);
        std::vector<FS_POINTF> v(n);
        if (n < 3 || FPDFAnnot_GetVertices(annot, v.data(), n) != n) return false;
        for (auto& p : v) std::tie(p.x, p.y) = space.to_display(p.x, p.y);
        if (m.kind == MarkupKind::AreaPolygon) {
            m.points.clear();
            for (const auto& p : v) m.points.emplace_back(p.x, p.y);
        } else {
            PdfRect box{v[0].x, v[0].y, v[0].x, v[0].y};
            for (const auto& p : v) {
                box.left = std::min(box.left, p.x);
                box.right = std::max(box.right, p.x);
                box.bottom = std::min(box.bottom, p.y);
                box.top = std::max(box.top, p.y);
            }
            // Our clouds are rectangles. Leave a reshaped one alone rather than squaring it off.
            for (const auto& p : v) {
                const bool on_x = std::fabs(p.x - box.left) < 0.05f || std::fabs(p.x - box.right) < 0.05f;
                const bool on_y = std::fabs(p.y - box.bottom) < 0.05f || std::fabs(p.y - box.top) < 0.05f;
                if (!on_x || !on_y) return false;
            }
            m.rect = box;
        }
    } else if (native && subtype == FPDF_ANNOT_INK) {
        if (FPDFAnnot_GetInkListCount(annot) != 1) return false; // we only have single strokes
        const unsigned long n = FPDFAnnot_GetInkListPath(annot, 0, nullptr, 0);
        std::vector<FS_POINTF> v(n);
        if (n < 2 || FPDFAnnot_GetInkListPath(annot, 0, v.data(), n) != n) return false;
        for (auto& p : v) std::tie(p.x, p.y) = space.to_display(p.x, p.y);
        m.points.clear();
        for (const auto& p : v) m.points.emplace_back(p.x, p.y);
    }

    unsigned int r = 0, g = 0, b = 0;
    if (m.kind != MarkupKind::StampPaste && appearance_color(annot, m.kind, r, g, b)) {
        m.color_rgba = with_rgb(m.color_rgba, r, g, b);
    }
    if (m.kind == MarkupKind::StampPaste) {
        PageBitmap picture;
        if (!read_stamp_bitmap(annot, picture)) return false;
        m.stamp_bitmap = std::move(picture);
    }

    m.uid = get_string(annot, "NM");
    m.text = normalize_text(get_string(annot, "Contents"));
    if (is_text_kind(m.kind)) {
        // Some editors keep line breaks only in the rich text. Use it if it says the same thing.
        const std::string rich = normalize_text(rich_text_to_plain(get_string(annot, "RC")));
        if (!rich.empty() && without_spaces(rich) == without_spaces(m.text)) m.text = rich;
    }
    m.author = get_string(annot, "T");
    m.group = get_string(annot, kKeyGroup);
    out = std::move(m);
    return true;
}

bool may_contain_markups(const std::vector<std::uint8_t>& pdf) {
    const std::string_view data(reinterpret_cast<const char*>(pdf.data()), pdf.size());
    const std::string marker = std::string("/") + kKeyKind;
    if (data.find(marker) != std::string_view::npos) return true;
    if (data.find("/Encrypt") != std::string_view::npos) return true; // cannot look inside

    // Other editors may have repacked our annotations into compressed object streams.
    for (std::size_t p = data.find("/ObjStm"); p != std::string_view::npos; p = data.find("/ObjStm", p + 7)) {
        std::size_t s = data.find("stream", p);
        if (s == std::string_view::npos || s - p > 4096) continue;
        s += 6;
        if (s < data.size() && data[s] == '\r') ++s;
        if (s < data.size() && data[s] == '\n') ++s;
        const std::size_t end = data.find("endstream", s);
        if (end == std::string_view::npos || end - s > static_cast<std::size_t>(std::numeric_limits<int>::max())) continue;
        int out_len = 0;
        char* out = stbi_zlib_decode_malloc(data.data() + s, static_cast<int>(end - s), &out_len);
        if (out == nullptr) return true; // unknown encoding: check the pages to be sure
        const bool hit = std::string_view(out, static_cast<std::size_t>(out_len)).find(marker) != std::string_view::npos;
        std::free(out);
        if (hit) return true;
    }
    return false;
}

bool same_markup(const MarkupItem& a, const MarkupItem& b) {
    return a.uid == b.uid && a.page_index == b.page_index && a.kind == b.kind && a.rect.left == b.rect.left &&
           a.rect.bottom == b.rect.bottom && a.rect.right == b.rect.right && a.rect.top == b.rect.top &&
           a.points == b.points && a.color_rgba == b.color_rgba && a.stroke_width == b.stroke_width &&
           a.font_size == b.font_size && a.text == b.text && a.author == b.author && a.group == b.group &&
           (a.stamp_bitmap.shares_with(b.stamp_bitmap) ||
            (a.stamp_bitmap->width == b.stamp_bitmap->width && a.stamp_bitmap->height == b.stamp_bitmap->height &&
             a.stamp_bitmap->bgra == b.stamp_bitmap->bgra));
}

} // namespace hb::pdf::detail
