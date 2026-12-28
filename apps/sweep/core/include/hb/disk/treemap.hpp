#pragma once

#include "hb/disk/tree.hpp"

#include <cstdint>
#include <string_view>
#include <vector>

namespace hb::disk {

enum class FileCategory : std::uint8_t {
    Other = 0,
    Folder = 1,
    Video = 2,
    Image = 3,
    Audio = 4,
    Archive = 5,
    Document = 6,
    Code = 7,
    Executable = 8,
};

struct Rect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;

    bool contains(float px, float py) const noexcept {
        return px >= x && px < (x + w) && py >= y && py < (y + h);
    }
};

struct TreemapTile {
    std::uint32_t node_id = kInvalidNode;
    Rect rect{};
    std::uint8_t category = 0;
    bool is_dir = false;
};

FileCategory classify_extension(std::string_view name_utf8);

std::vector<TreemapTile> compute_treemap(const ScanTree& tree,
                                         std::uint32_t root_id,
                                         Rect bounds,
                                         int max_depth = 3,
                                         float min_tile_px = 4.0f);

} // namespace hb::disk
