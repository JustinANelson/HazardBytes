#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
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

// A picture that never changes. Copies, such as those in the undo steps, share one piece of memory.
class SharedBitmap {
public:
    SharedBitmap() = default;
    SharedBitmap(PageBitmap picture) : picture_(std::make_shared<const PageBitmap>(std::move(picture))) {}
    const PageBitmap& get() const noexcept {
        static const PageBitmap none;
        return picture_ ? *picture_ : none;
    }
    operator const PageBitmap&() const noexcept { return get(); }
    const PageBitmap* operator->() const noexcept { return &get(); }
    bool empty() const noexcept { return get().empty(); }
    bool shares_with(const SharedBitmap& other) const noexcept { return picture_ == other.picture_; }

private:
    std::shared_ptr<const PageBitmap> picture_;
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

// The text of one page, prepared for searching: runs of white space are a single space, and curly
// quotes and long dashes are plain ones. Every character has its box, in quarter points as displayed.
struct PageText {
    std::u16string text;
    std::vector<std::array<std::int16_t, 4>> boxes; // left, bottom, right, top; all zero for white space
};

// Searches text that has already been read, so it needs no document and is quick.
std::vector<SearchMatch> find_in_page_text(const PageText& page, int page_index, std::string_view query_utf8,
                                           bool match_case, int max_matches);

// A place on a page that leads to another sheet of the same file.
struct SheetLink {
    PdfRect box;
    int target_page = -1;
    std::string detail;               // "3" in "3/M5.01", if given
    bool has_spot = false;            // the link names a point on the target page
    float spot_x = 0.0f, spot_y = 0.0f;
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
    std::string group; // CountPin: name of the count it belongs to
    SharedBitmap stamp_bitmap; // High-DPI BGRA snapshot for StampPaste
};

// Safe to use from several threads: calls into PDFium, which is not thread-safe, run one at a time.
class PdfDocument;

// A piece of a sheet as seen on screen.
struct ViewPart {
    const PdfDocument* doc = nullptr;
    const std::vector<MarkupItem>* markups = nullptr; // drawn on top; may be null
    int page_index = 0;
    PdfRect region;
    int rotation_steps = 0;
};

// Saves one view, or two side by side, as a one-page PDF at the size of the sheet. Lines and text stay
// sharp and searchable. The sheet is cropped, not cut: what lies outside the view stays in the file, hidden.
bool export_view_pdf(const std::vector<ViewPart>& parts, const std::filesystem::path& out_path,
                     std::string* error_out = nullptr);
// The same as an image, `scale` pixels per point (less if it would be larger than kMaxPagePixels).
PageBitmap render_view(const std::vector<ViewPart>& parts, float scale);

class PdfDocument {
public:
    PdfDocument();
    ~PdfDocument();

    PdfDocument(const PdfDocument&) = delete;
    PdfDocument& operator=(const PdfDocument&) = delete;

    // With import_markups, markups saved by HazardBytes become saved_markups() and are no longer drawn
    // by render_page(). Annotations from other programs are always left in place and drawn.
    // If it fails, the document that was open stays open.
    bool open(const std::filesystem::path& path, std::string* error_out = nullptr, bool import_markups = true);
    void close();
    bool has_changed_on_disk() const;
    // Work goes on in the copy that save_copy() just wrote there.
    void continue_in(const std::filesystem::path& saved_copy);

    bool is_open() const noexcept { return doc_ != nullptr; }
    const std::filesystem::path& path() const noexcept { return path_; }
    int page_count() const;
    const std::vector<MarkupItem>& saved_markups() const noexcept { return saved_markups_; }
    bool page_size_pts(int page_index, float& width, float& height) const;

    // keep_loaded: hold on to the page, which makes drawing it again much faster.
    PageBitmap render_page(int page_index, float scale, int rotation_steps = 0, bool keep_loaded = true) const;
    // Part of the page at full sharpness, at any scale. x, y, width and height are pixels of the whole
    // rotated page at `scale`, measured from its top-left corner.
    PageBitmap render_region(int page_index, float scale, int rotation_steps,
                             int x, int y, int width, int height) const;
    // render_page() never makes an image larger than this on either side.
    static constexpr float kMaxPagePixels = 4096.0f;
    PageBitmap copy_region(int page_index, PdfRect pdf_rect, float dpi_scale = 2.5f) const;

    std::vector<BookmarkItem> read_outline() const;
    // Links stored in the file that lead to another page. Web addresses are left out.
    std::vector<SheetLink> read_links(int page_index) const;
    std::string page_label(int page_index) const;
    // Safe to call from a background thread.
    PageText read_page_text(int page_index) const;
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
    int page_count_ = 0;
    std::vector<std::pair<float, float>> page_sizes_;

    // The last few pages drawn, most recent last. Only used while PDFium is locked.
    static constexpr std::size_t kLoadedPages = 4;
    mutable std::vector<std::pair<int, void*>> loaded_pages_; // FPDF_PAGE
    void* loaded_page(int page_index) const;
    void close_loaded_pages() const;

    friend void* compose_view(const std::vector<ViewPart>& parts, std::string* error_out);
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
// Makes a picture of a drawing smaller while keeping thin lines and lettering dark, as on the sheet itself.
// Returns an empty bitmap if the new size isn't smaller.
PageBitmap shrink_drawing(const PageBitmap& src, int width, int height);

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
