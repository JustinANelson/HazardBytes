#pragma once

#include "hb/disk/tree.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace hb::disk {

// Safety guard: returns true for OS roots, Windows system directories, Program Files,
// top-level Users folder, Recycle Bin, System Volume Information, and root boot/page files.
bool is_protected_system_path(std::string_view path_utf8);

struct FileEntry {
    std::uint32_t node_id = kInvalidNode;
    std::uint64_t size = 0;
    std::uint32_t mtime_unix = 0;
};

std::string format_unix_date(std::uint32_t mtime_unix);

std::vector<FileEntry> compute_top_files(const ScanTree& tree,
                                         std::uint32_t root_id,
                                         std::size_t limit = 500,
                                         std::uint64_t min_age_seconds = 0);

struct ExtensionStat {
    std::string ext;
    std::uint8_t category = 0;
    std::uint64_t total_bytes = 0;
    std::uint32_t file_count = 0;
};

std::vector<ExtensionStat> compute_extension_stats(const ScanTree& tree,
                                                   std::uint32_t root_id);

struct DuplicateGroup {
    std::uint64_t file_size = 0;
    std::string sha256_hex;
    std::vector<std::uint32_t> node_ids;

    std::uint64_t wasted_bytes() const noexcept {
        return node_ids.size() > 1 ? file_size * (node_ids.size() - 1) : 0;
    }
};

struct DuplicateScanSnapshot {
    int stage = 0; // 1: size grouping, 2: partial hash, 3: SHA-256
    std::uint64_t candidates = 0;
    std::uint64_t hashed = 0;
    std::uint64_t groups_found = 0;
    std::uint64_t wasted_bytes = 0;
    bool running = false;
    bool done = false;
    bool cancelled = false;
};

struct DuplicateScanProgress {
    std::atomic<int> stage{0};
    std::atomic<std::uint64_t> candidates{0};
    std::atomic<std::uint64_t> hashed{0};
    std::atomic<std::uint64_t> groups_found{0};
    std::atomic<std::uint64_t> wasted_bytes{0};
    std::atomic<bool> done{false};
    std::atomic<bool> cancelled{false};

    void reset() {
        stage.store(0, std::memory_order_relaxed);
        candidates.store(0, std::memory_order_relaxed);
        hashed.store(0, std::memory_order_relaxed);
        groups_found.store(0, std::memory_order_relaxed);
        wasted_bytes.store(0, std::memory_order_relaxed);
        done.store(false, std::memory_order_relaxed);
        cancelled.store(false, std::memory_order_relaxed);
    }
};

std::string sha256_file_hex(const std::filesystem::path& path,
                            std::atomic<bool>* cancel_flag = nullptr);

std::vector<DuplicateGroup> find_duplicates_sync(const ScanTree& tree,
                                                 std::uint32_t root_id,
                                                 std::uint64_t min_size_bytes = 1024ULL * 1024ULL,
                                                 std::atomic<bool>* cancel_flag = nullptr,
                                                 DuplicateScanProgress* progress = nullptr);

class DuplicateScanner {
public:
    DuplicateScanner() = default;
    ~DuplicateScanner();

    DuplicateScanner(const DuplicateScanner&) = delete;
    DuplicateScanner& operator=(const DuplicateScanner&) = delete;

    void start(std::shared_ptr<const ScanTree> tree, std::uint32_t root_id, std::uint64_t min_size_bytes);
    void cancel();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    std::uint64_t generation() const noexcept { return generation_.load(std::memory_order_acquire); }
    DuplicateScanSnapshot snapshot_progress() const;
    std::vector<DuplicateGroup> result() const;
    void clear();

private:
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_flag_{false};
    std::atomic<std::uint64_t> generation_{0};
    DuplicateScanProgress progress_;

    mutable std::mutex result_mutex_;
    std::vector<DuplicateGroup> result_;
    std::thread worker_;
};

struct FolderGrowth {
    std::string path;
    std::int64_t delta_bytes = 0;
    std::uint64_t old_bytes = 0;
    std::uint64_t new_bytes = 0;
};

bool save_dir_snapshot(const ScanTree& tree,
                       const std::filesystem::path& out_path,
                       std::uint64_t min_dir_bytes = 1024ULL * 1024ULL);

std::vector<FolderGrowth> diff_with_snapshot(const ScanTree& current_tree,
                                             const std::filesystem::path& old_snapshot_path,
                                             std::size_t limit = 100);

struct InstalledApp {
    std::string name;
    std::string publisher;
    std::string version;
    std::string install_date;
    std::uint64_t estimated_bytes = 0;
    std::string install_location;
};

std::vector<InstalledApp> enumerate_installed_apps();

std::string csv_escape(std::string_view s);
bool export_folder_csv(const ScanTree& tree, std::uint32_t root_id, const std::filesystem::path& out_path);
bool export_top_files_csv(const ScanTree& tree, const std::vector<FileEntry>& files, const std::filesystem::path& out_path);
bool export_extensions_csv(const std::vector<ExtensionStat>& stats, std::uint64_t total_bytes, const std::filesystem::path& out_path);

} // namespace hb::disk
