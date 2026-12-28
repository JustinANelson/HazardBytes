#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace hb::disk {

enum class CleanupCategory : std::uint8_t {
    WindowsTemp = 0,
    CrashDumps = 1,
    ThumbnailCache = 2,
    ShaderCache = 3,
    BrowserCache = 4,
    DevCache = 5,
    RecycleBin = 6,
};

struct CleanupTarget {
    std::string id;
    std::string name;
    std::string description;
    CleanupCategory category = CleanupCategory::WindowsTemp;
    std::vector<std::filesystem::path> paths;
    std::string filename_prefix; // Optional prefix filter (e.g. "thumbcache_")
    bool default_selected = false;
    bool is_recycle_bin = false;

    // Populated by analyze_cleanup_targets
    std::uint64_t total_bytes = 0;
    std::uint64_t file_count = 0;
    bool exists = false;
};

struct CleanupReport {
    std::uint64_t bytes_freed = 0;
    std::uint64_t files_removed = 0;
    std::uint64_t files_skipped = 0;
};

const char* cleanup_category_name(CleanupCategory cat);
std::vector<CleanupTarget> discover_cleanup_targets();
void analyze_cleanup_targets(std::vector<CleanupTarget>& targets, std::atomic<bool>* cancel_flag = nullptr);
CleanupReport clean_target(const CleanupTarget& target, std::atomic<bool>* cancel_flag = nullptr);

} // namespace hb::disk
