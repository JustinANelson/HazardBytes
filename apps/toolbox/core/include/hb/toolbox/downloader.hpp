#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

namespace hb::toolbox {

struct DownloadProgress {
    std::atomic<std::uint64_t> bytes_received{0};
    std::atomic<std::uint64_t> total_bytes{0};
    std::atomic<bool> done{false};
    std::atomic<bool> ok{false};

    void reset() {
        bytes_received.store(0, std::memory_order_relaxed);
        total_bytes.store(0, std::memory_order_relaxed);
        done.store(false, std::memory_order_relaxed);
        ok.store(false, std::memory_order_relaxed);
    }
};

struct DownloadResult {
    bool ok = false;
    std::string sha256_hex;
    std::string error;
};

// Downloads a file over HTTP/HTTPS (WinHTTP on Windows) or copies from a local/file:// path
// to <dest_path>.part, verifies SHA-256 when expected_sha256_hex is provided, deletes .part
// immediately on mismatch/failure, and atomically replaces dest_path on success.
DownloadResult download_file_verified(const std::string& url_or_path,
                                      const std::filesystem::path& dest_path,
                                      std::string_view expected_sha256_hex = {},
                                      std::atomic<bool>* cancel_flag = nullptr,
                                      DownloadProgress* progress = nullptr);

// Parses "<64-hex>  <filename>" lines from a SHA256SUMS.txt manifest.
std::unordered_map<std::string, std::string> parse_sha256sums(std::string_view text);
std::unordered_map<std::string, std::string> fetch_sha256sums(const std::string& url_or_path);
// Newest release tag in a GitHub releases.atom feed, or empty.
std::string parse_newest_release_tag(std::string_view atom_feed);
// Semantic version comparison; a leading "v" is ignored. False if either is not a version.
bool is_newer_version(std::string_view candidate, std::string_view current);
// Newest GitHub release tag, including pre-releases (returns e.g. "v0.1.0-alpha.4" or empty on offline/error).
std::string fetch_latest_release_tag(const std::string& repo_slug = "JustinANelson/HazardBytes");

} // namespace hb::toolbox
