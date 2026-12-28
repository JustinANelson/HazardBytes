#include "hb/disk/treemap.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>

namespace hb::disk {
namespace {

bool eq_icase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

template <std::size_t N>
bool in_list(std::string_view ext, const char* const (&list)[N]) {
    for (const char* item : list) {
        if (eq_icase(ext, item)) {
            return true;
        }
    }
    return false;
}

struct WeightedItem {
    std::uint32_t node_id = 0;
    double area = 0.0;
};

double worst_aspect(const std::vector<WeightedItem>& row, double short_side) {
    if (row.empty() || short_side <= 0.0) {
        return std::numeric_limits<double>::max();
    }
    double sum = 0.0;
    double min_a = row.front().area;
    double max_a = row.front().area;
    for (const auto& item : row) {
        sum += item.area;
        min_a = std::min(min_a, item.area);
        max_a = std::max(max_a, item.area);
    }
    if (min_a <= 0.0 || sum <= 0.0) {
        return std::numeric_limits<double>::max();
    }
    const double s2 = short_side * short_side;
    const double sum2 = sum * sum;
    return std::max((s2 * max_a) / sum2, sum2 / (s2 * min_a));
}

void layout_row(const std::vector<WeightedItem>& row,
                Rect& rem,
                std::vector<std::pair<std::uint32_t, Rect>>& out) {
    double sum = 0.0;
    for (const auto& item : row) {
        sum += item.area;
    }
    if (sum <= 0.0 || rem.w <= 0.0f || rem.h <= 0.0f) {
        return;
    }

    const bool horizontal = rem.w < rem.h; // lay row across shorter edge
    if (horizontal) {
        const float row_h = std::min(rem.h, static_cast<float>(sum / rem.w));
        float cx = rem.x;
        for (std::size_t i = 0; i < row.size(); ++i) {
            const float w = (i + 1 == row.size())
                                ? (rem.x + rem.w - cx)
                                : static_cast<float>(row[i].area / row_h);
            out.emplace_back(row[i].node_id, Rect{cx, rem.y, std::max(0.0f, w), std::max(0.0f, row_h)});
            cx += w;
        }
        rem.y += row_h;
        rem.h = std::max(0.0f, rem.h - row_h);
    } else {
        const float row_w = std::min(rem.w, static_cast<float>(sum / rem.h));
        float cy = rem.y;
        for (std::size_t i = 0; i < row.size(); ++i) {
            const float h = (i + 1 == row.size())
                                ? (rem.y + rem.h - cy)
                                : static_cast<float>(row[i].area / row_w);
            out.emplace_back(row[i].node_id, Rect{rem.x, cy, std::max(0.0f, row_w), std::max(0.0f, h)});
            cy += h;
        }
        rem.x += row_w;
        rem.w = std::max(0.0f, rem.w - row_w);
    }
}

void squarify_children(const ScanTree& tree,
                       std::uint32_t parent_id,
                       Rect bounds,
                       int depth_left,
                       float min_tile_px,
                       std::vector<TreemapTile>& out) {
    if (bounds.w < min_tile_px || bounds.h < min_tile_px || !tree.valid(parent_id)) {
        return;
    }

    std::vector<std::uint32_t> children = tree.children_of(parent_id);
    std::uint64_t total_size = 0;
    for (std::uint32_t c : children) {
        total_size += tree.nodes[c].size;
    }
    if (total_size == 0) {
        return;
    }

    const double total_area = static_cast<double>(bounds.w) * static_cast<double>(bounds.h);
    std::vector<WeightedItem> items;
    items.reserve(children.size());
    for (std::uint32_t c : children) {
        const std::uint64_t sz = tree.nodes[c].size;
        if (sz == 0) {
            continue;
        }
        const double area = (static_cast<double>(sz) / static_cast<double>(total_size)) * total_area;
        if (area >= 1.0) {
            items.push_back(WeightedItem{c, area});
        }
    }

    if (items.empty()) {
        return;
    }

    std::sort(items.begin(), items.end(), [](const WeightedItem& a, const WeightedItem& b) {
        return a.area > b.area;
    });

    Rect rem = bounds;
    std::vector<WeightedItem> row;
    std::vector<std::pair<std::uint32_t, Rect>> placed;
    placed.reserve(items.size());

    for (const WeightedItem& item : items) {
        const double short_side = std::min(rem.w, rem.h);
        if (short_side <= 0.0) {
            break;
        }
        if (row.empty()) {
            row.push_back(item);
            continue;
        }
        const double current_worst = worst_aspect(row, short_side);
        row.push_back(item);
        const double new_worst = worst_aspect(row, short_side);
        if (new_worst > current_worst) {
            row.pop_back();
            layout_row(row, rem, placed);
            row.clear();
            row.push_back(item);
        }
    }
    if (!row.empty()) {
        layout_row(row, rem, placed);
    }

    for (const auto& [cid, r] : placed) {
        if (r.w < min_tile_px || r.h < min_tile_px) {
            continue;
        }
        const Node& node = tree.nodes[cid];
        const bool is_dir = node.is_dir();
        if (is_dir && depth_left > 1 && node.first_child != kInvalidNode && r.w >= 18.0f && r.h >= 18.0f) {
            // Leave a thin inset so folder nesting reads clearly.
            constexpr float kPad = 2.0f;
            const Rect inner{r.x + kPad, r.y + kPad, r.w - 2.0f * kPad, r.h - 2.0f * kPad};
            const std::size_t before = out.size();
            squarify_children(tree, cid, inner, depth_left - 1, min_tile_px, out);
            if (out.size() == before) {
                out.push_back(TreemapTile{cid, r, static_cast<std::uint8_t>(FileCategory::Folder), true});
            }
        } else {
            const FileCategory cat = is_dir ? FileCategory::Folder : classify_extension(tree.name_of(cid));
            out.push_back(TreemapTile{cid, r, static_cast<std::uint8_t>(cat), is_dir});
        }
    }
}

} // namespace

FileCategory classify_extension(std::string_view name_utf8) {
    const std::size_t dot = name_utf8.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= name_utf8.size()) {
        return FileCategory::Other;
    }
    const std::string_view ext = name_utf8.substr(dot + 1);

    static constexpr const char* kVideo[] = {"mp4", "mkv", "avi", "mov", "wmv", "webm", "flv", "m4v"};
    static constexpr const char* kImage[] = {"png", "jpg", "jpeg", "gif", "webp", "bmp", "svg", "tiff", "psd", "ico"};
    static constexpr const char* kAudio[] = {"mp3", "wav", "flac", "ogg", "m4a", "aac", "opus", "wma"};
    static constexpr const char* kArchive[] = {"zip", "7z", "rar", "tar", "gz", "xz", "bz2", "zst", "iso"};
    static constexpr const char* kDoc[] = {"pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "txt", "md", "csv", "epub"};
    static constexpr const char* kCode[] = {"cpp", "cc", "cxx", "c", "h", "hpp", "py", "js", "ts", "rs", "go", "java", "kt", "cs", "json", "xml", "yaml", "yml", "toml", "cmake", "html", "css", "sql", "sh", "ps1"};
    static constexpr const char* kExe[] = {"exe", "dll", "lib", "a", "so", "msi", "sys", "obj", "o", "pdb", "apk", "jar"};

    if (in_list(ext, kVideo)) return FileCategory::Video;
    if (in_list(ext, kImage)) return FileCategory::Image;
    if (in_list(ext, kAudio)) return FileCategory::Audio;
    if (in_list(ext, kArchive)) return FileCategory::Archive;
    if (in_list(ext, kDoc)) return FileCategory::Document;
    if (in_list(ext, kCode)) return FileCategory::Code;
    if (in_list(ext, kExe)) return FileCategory::Executable;
    return FileCategory::Other;
}

std::vector<TreemapTile> compute_treemap(const ScanTree& tree,
                                         std::uint32_t root_id,
                                         Rect bounds,
                                         int max_depth,
                                         float min_tile_px) {
    std::vector<TreemapTile> tiles;
    if (!tree.valid(root_id) || bounds.w <= 0.0f || bounds.h <= 0.0f) {
        return tiles;
    }
    squarify_children(tree, root_id, bounds, max_depth, min_tile_px, tiles);
    return tiles;
}

} // namespace hb::disk
