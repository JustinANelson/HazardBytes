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
    int min_age_hours = 0;       // Newer files are left alone: a running installer may still need them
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

struct CleanupFilePreview {
    std::filesystem::path path;
    std::uint64_t bytes = 0;
};

struct ArtifactHit {
    std::filesystem::path path;
    std::string kind; // "Empty Folder" or dev cache folder name (e.g. "node_modules")
    std::uint64_t bytes = 0;
};

const char* cleanup_category_name(CleanupCategory cat);
// %TEMP% can be set to anything. It is only offered for cleaning when a folder in it is called Temp or Tmp.
bool looks_like_temp_folder(const std::filesystem::path& p);

std::vector<CleanupTarget> discover_cleanup_targets();
void analyze_cleanup_targets(std::vector<CleanupTarget>& targets, std::atomic<bool>* cancel_flag = nullptr);
std::vector<CleanupFilePreview> preview_cleanup_target(const CleanupTarget& target, std::size_t limit = 25);
std::vector<ArtifactHit> find_empty_and_dev_artifacts(const std::filesystem::path& root,
                                                      std::size_t max_hits = 200,
                                                      std::atomic<bool>* cancel_flag = nullptr);
CleanupReport clean_target(const CleanupTarget& target, std::atomic<bool>* cancel_flag = nullptr);

} // namespace hb::disk
