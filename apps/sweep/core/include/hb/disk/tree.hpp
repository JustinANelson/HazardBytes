#pragma once

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace hb::disk {

constexpr std::uint32_t kInvalidNode = std::numeric_limits<std::uint32_t>::max();

constexpr std::uint16_t kFlagDir = 1u << 0;
constexpr std::uint16_t kFlagReparse = 1u << 1;
constexpr std::uint16_t kFlagAccessDenied = 1u << 2;
constexpr std::uint16_t kFlagDeleted = 1u << 3;
constexpr std::uint16_t kFlagCloudPlaceholder = 1u << 4;

enum class ScanMethod : std::uint8_t {
    Win32Fast = 0,
    NtfsMft = 1,
    StdFs = 2,
};

struct Node {
    std::uint32_t parent = kInvalidNode;
    std::uint32_t first_child = kInvalidNode;
    std::uint32_t next_sibling = kInvalidNode;
    std::uint32_t name_offset = 0;
    std::uint16_t name_len = 0;
    std::uint16_t flags = 0;
    std::uint64_t size = 0;
    std::uint32_t file_count = 0;
    std::uint32_t dir_count = 0;
    std::uint32_t mtime_unix = 0;

    bool is_dir() const noexcept { return (flags & kFlagDir) != 0; }
    bool is_reparse() const noexcept { return (flags & kFlagReparse) != 0; }
    bool access_denied() const noexcept { return (flags & kFlagAccessDenied) != 0; }
    bool is_deleted() const noexcept { return (flags & kFlagDeleted) != 0; }
    bool is_cloud_placeholder() const noexcept { return (flags & kFlagCloudPlaceholder) != 0; }
};

struct ScanTree {
    std::vector<Node> nodes;
    std::vector<char> name_pool;
    std::string root_path;
    ScanMethod method = ScanMethod::Win32Fast;
    double elapsed_sec = 0.0;
    std::uint64_t error_count = 0;

    void clear();
    std::uint32_t add_node(std::uint32_t parent,
                           std::string_view name_utf8,
                           bool is_dir,
                           std::uint64_t size,
                           std::uint16_t extra_flags = 0,
                           std::uint32_t mtime_unix = 0);

    bool valid(std::uint32_t node_id) const noexcept { return node_id < nodes.size(); }
    std::string_view name_of(std::uint32_t node_id) const noexcept;
    std::string full_path(std::uint32_t node_id) const;
    std::vector<std::uint32_t> children_of(std::uint32_t node_id, bool skip_deleted = true) const;
    void finalize_totals_and_sort();
    void mark_deleted_and_recompute(std::uint32_t node_id);
};

} // namespace hb::disk
