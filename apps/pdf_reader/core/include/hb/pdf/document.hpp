#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hb::pdf {

struct PageBitmap {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> bgra; // tightly packed width * height * 4

    bool empty() const noexcept { return width <= 0 || height <= 0 || bgra.empty(); }
};

// Points on the page as displayed: origin at the bottom-left of the visible page after the page's own
// rotation and cropping, Y increases upward. PdfDocument converts to and from the file's coordinates.
struct PdfRect {
    float left = 0.0f;
    float bottom = 0.0f;
    float right = 0.0f;
    float top = 0.0f;

    PdfRect normalized() const noexcept;
    float width() const noexcept;
    float height() const noexcept;
    bool contains(float x, float y) const noexcept;
};

struct BookmarkItem {
    std::string title;
    int page_index = 0;
    int depth = 0;
    bool is_custom = false;
};

struct SearchMatch {
    int page_index = 0;
    int char_index = 0;
    int char_count = 0;
    std::string snippet;
    std::vector<PdfRect> boxes;
};

enum class MarkupKind : std::uint8_t {
    StampPaste = 0,
    CommentNote = 1,
    TextBox = 2,
    Highlight = 3,
    BoxRect = 4,
    Arrow = 5,
    Freehand = 6,
    RevisionCloud = 7,
    MeasureLine = 8,
    AreaPolygon = 9,
    CountPin = 10,
    Callout = 11,
};

const char* markup_kind_name(MarkupKind kind);

struct MarkupItem {
    std::uint32_t id = 0;
    std::string uid; // permanent identity across saves (PDF /NM)
    int page_index = 0;
    MarkupKind kind = MarkupKind::BoxRect;
    PdfRect rect{};
    std::vector<std::pair<float, float>> points; // Freehand stroke in PDF pts
    std::uint32_t color_rgba = 0xE11D48FFu;      // RRGGBBAA
    float stroke_width = 2.0f;
    float font_size = 14.0f;
    std::string text;
    std::string author;
    PageBitmap stamp_bitmap; // High-DPI BGRA snapshot for StampPaste
};

class PdfDocument {
public:
    PdfDocument();
    ~PdfDocument();

    PdfDocument(const PdfDocument&) = delete;
    PdfDocument& operator=(const PdfDocument&) = delete;

    // With import_markups, markups saved by HazardBytes become saved_markups() and are no longer drawn
    // by render_page(). Annotations from other programs are always left in place and drawn.
    bool open(const std::filesystem::path& path, std::string* error_out = nullptr, bool import_markups = true);
    void close();
    bool has_changed_on_disk() const;

    bool is_open() const noexcept { return doc_ != nullptr; }
    const std::filesystem::path& path() const noexcept { return path_; }
    int page_count() const;
    const std::vector<MarkupItem>& saved_markups() const noexcept { return saved_markups_; }
    bool page_size_pts(int page_index, float& width, float& height) const;

    PageBitmap render_page(int page_index, float scale, int rotation_steps = 0) const;
    PageBitmap copy_region(int page_index, PdfRect pdf_rect, float dpi_scale = 2.5f) const;

    std::vector<BookmarkItem> read_outline() const;
    std::vector<SearchMatch> search_text(std::string_view query_utf8,
                                         bool match_case = false,
                                         int max_matches = 500) const;
    std::string extract_text_in_rect(int page_index, PdfRect pdf_rect) const;

    // Writes markups as standard, editable PDF annotations, or burns them into the page if flatten.
    // `markups` is the complete list: saved markups missing from it are deleted from the copy.
    bool save_copy(const std::filesystem::path& out_path,
                   const std::vector<MarkupItem>& markups,
                   std::string* error_out = nullptr,
                   bool flatten = false) const;
    bool export_page_png(int page_index,
                         float scale,
                         int rotation_steps,
                         const std::vector<MarkupItem>& markups,
                         const std::filesystem::path& out_png,
                         std::string* error_out = nullptr) const;

    // Page Organizer (powered by PDFium FPDF_ImportPages)
    bool extract_pages(std::string_view page_range,
                       const std::filesystem::path& out_path,
                       std::string* error_out = nullptr) const;
    bool merge_with_pdf(const std::filesystem::path& append_pdf_path,
                        const std::filesystem::path& out_path,
                        std::string* error_out = nullptr) const;

private:
    void* doc_ = nullptr; // FPDF_DOCUMENT
    std::filesystem::path path_;
    std::vector<MarkupItem> saved_markups_;
    std::vector<std::uint8_t> file_bytes_;
    std::filesystem::file_time_type loaded_mtime_{};
    bool has_loaded_mtime_ = false;
};

std::string make_markup_uid();

// Pure geometry & comparison helpers (shared by UI canvas and PDF export)
std::vector<std::pair<float, float>> generate_revision_cloud_points(PdfRect rect, float arc_radius = 10.0f);
std::pair<float, float> snap_point_ortho(float x0, float y0, float x1, float y1);
std::pair<float, float> compute_polygon_area_perimeter_pts(const std::vector<std::pair<float, float>>& pts);
std::string format_area_perimeter(float area_pts2, float perim_pts, float pts_per_unit, bool metric);
std::string format_measurement(float pdf_dist_pts, float pts_per_unit, bool metric);
PageBitmap compute_visual_diff(const PageBitmap& rev_a, const PageBitmap& rev_b);

bool export_markups_csv(const std::vector<MarkupItem>& markups,
                        const std::filesystem::path& out_path,
                        const std::vector<BookmarkItem>& bookmarks = {});
bool export_markups_markdown(const std::vector<MarkupItem>& markups,
                             std::string_view doc_name,
                             const std::filesystem::path& out_path);

std::filesystem::path bookmarks_sidecar_path(const std::filesystem::path& pdf_path);
std::vector<BookmarkItem> load_custom_bookmarks(const std::filesystem::path& pdf_path);
bool save_custom_bookmarks(const std::filesystem::path& pdf_path,
                           const std::vector<BookmarkItem>& bookmarks);

} // namespace hb::pdf
