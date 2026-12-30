#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace hb::log {

struct HighlightRule {
    std::string name;
    std::string pattern; // Pipe-separated keywords (e.g. "ERROR|FATAL|CRIT")
    bool case_sensitive = false;
    bool enabled = true;
    std::uint32_t rgba = 0xEF4444FFu;
};

class LogFile {
public:
    LogFile() = default;
    ~LogFile();
    LogFile(const LogFile&) = delete;
    LogFile& operator=(const LogFile&) = delete;

    bool open(const std::filesystem::path& path, std::string* err = nullptr);
    void close();
    bool is_open() const;

    const std::filesystem::path& path() const { return path_; }
    std::uint64_t file_size() const { return file_size_; }
    std::size_t line_count() const { return line_offsets_.size(); }

    // Checks if file grew or truncated/rotated; returns true if new lines or reset occurred.
    bool check_for_updates(bool& truncated_out);

    // Reads a single line (without trailing CR/LF) using a small sliding read cache.
    std::string read_line(std::size_t line_idx, std::size_t max_bytes = 32768) const;

private:
    std::uint64_t query_disk_size() const;
    bool read_at(std::uint64_t offset, std::uint8_t* dst, std::size_t count, std::size_t& bytes_read) const;
    std::vector<std::uint8_t> read_first_bytes() const;
    std::vector<std::uint8_t> first_bytes_;
    void index_from(std::uint64_t start_offset, bool reset);

    std::filesystem::path path_;
    std::uint64_t file_size_ = 0;
    std::uint64_t indexed_bytes_ = 0;
    bool ends_with_newline_ = true;
    std::vector<std::uint64_t> line_offsets_;

    mutable std::uint64_t cache_start_ = 0;
    mutable std::vector<std::uint8_t> cache_buf_;

#ifdef _WIN32
    void* handle_ = nullptr; // HANDLE
#else
    int fd_ = -1;
#endif
};

std::vector<HighlightRule> default_highlight_rules();
int match_highlight_rule(std::string_view line, const std::vector<HighlightRule>& rules);

std::vector<std::size_t> filter_lines(const LogFile& file,
                                      std::string_view query,
                                      bool case_sensitive,
                                      bool use_regex,
                                      std::atomic<bool>* cancel = nullptr,
                                      std::string* err = nullptr);

bool try_pretty_print_json(std::string_view line, std::string& pretty_out);

} // namespace hb::log
