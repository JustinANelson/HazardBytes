#pragma once

#include "hb/disk/tree.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hb::disk {

struct DriveInfo {
    std::string root;
    std::string label;
    std::uint64_t total_bytes = 0;
    std::uint64_t free_bytes = 0;
};

std::vector<DriveInfo> list_drives();

struct ScanSnapshot {
    std::uint64_t files_scanned = 0;
    std::uint64_t dirs_scanned = 0;
    std::uint64_t bytes_scanned = 0;
    std::uint64_t errors = 0;
    double elapsed_sec = 0.0;
    bool running = false;
    bool done = false;
    bool cancelled = false;
    std::string current_path;
};

struct ScanProgress {
    std::atomic<std::uint64_t> files_scanned{0};
    std::atomic<std::uint64_t> dirs_scanned{0};
    std::atomic<std::uint64_t> bytes_scanned{0};
    std::atomic<std::uint64_t> errors{0};
    std::atomic<bool> done{false};
    std::atomic<bool> cancelled{false};
    mutable std::mutex path_mutex;
    std::string current_path;

    void set_current_path(std::string path) {
        std::lock_guard<std::mutex> lock(path_mutex);
        current_path = std::move(path);
    }

    void reset() {
        files_scanned.store(0, std::memory_order_relaxed);
        dirs_scanned.store(0, std::memory_order_relaxed);
        bytes_scanned.store(0, std::memory_order_relaxed);
        errors.store(0, std::memory_order_relaxed);
        done.store(false, std::memory_order_relaxed);
        cancelled.store(false, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(path_mutex);
        current_path.clear();
    }
};

ScanTree scan_sync(const std::string& root_path,
                   std::atomic<bool>* cancel_flag = nullptr,
                   ScanProgress* progress = nullptr,
                   bool use_allocated_size = false);

class Scanner {
public:
    Scanner() = default;
    ~Scanner();

    Scanner(const Scanner&) = delete;
    Scanner& operator=(const Scanner&) = delete;

    void start(const std::string& root_path, bool use_allocated_size = false);
    void cancel();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    std::uint64_t generation() const noexcept { return generation_.load(std::memory_order_acquire); }
    ScanSnapshot snapshot_progress() const;
    std::shared_ptr<const ScanTree> result() const;
    std::shared_ptr<ScanTree> result_mutable() const;

private:
    std::atomic<bool> running_{false};
    std::atomic<bool> cancel_flag_{false};
    std::atomic<std::uint64_t> generation_{0};
    std::atomic<std::int64_t> start_time_ns_{0};
    ScanProgress progress_;

    mutable std::mutex result_mutex_;
    std::shared_ptr<ScanTree> result_;
    std::thread worker_;
};

} // namespace hb::disk
