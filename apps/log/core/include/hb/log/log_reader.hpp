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

// Lines are read from any thread, each with a cache of its own, as long as no thread calls open(), close()
// or check_for_updates() meanwhile.
class LogFile {
public:
    struct LineCache {
        std::uint64_t start = 0;
        std::vector<std::uint8_t> bytes;
    };

    LogFile() = default;
    ~LogFile();
    LogFile(const LogFile&) = delete;
    LogFile& operator=(const LogFile&) = delete;

    // `cancel` stops it early (it then returns false); `progress` receives the number of bytes gone through.
    bool open(const std::filesystem::path& path, std::string* err = nullptr,
              const std::atomic<bool>* cancel = nullptr, std::atomic<std::uint64_t>* progress = nullptr);
    void close();
    bool is_open() const;

    const std::filesystem::path& path() const { return path_; }
    std::uint64_t file_size() const { return file_size_; }
    std::size_t line_count() const { return line_offsets_.size(); }

    // Checks if file grew or truncated/rotated; returns true if new lines or reset occurred. Follows the name:
    // if the file was renamed and a new one took its place, the new one is read.
    bool check_for_updates(bool& truncated_out);

    // Reads a single line (without trailing CR/LF) as UTF-8 using a small sliding read cache.
    std::string read_line(std::size_t line_idx, std::size_t max_bytes = 32768) const {
        return read_line(line_idx, max_bytes, cache_);
    }
    std::string read_line(std::size_t line_idx, std::size_t max_bytes, LineCache& cache) const;

private:
    std::uint64_t query_disk_size() const;
    bool read_at(std::uint64_t offset, std::uint8_t* dst, std::size_t count, std::size_t& bytes_read) const;
    std::vector<std::uint8_t> read_first_bytes() const;
    std::vector<std::uint8_t> first_bytes_;
    void index_from(std::uint64_t start_offset, bool reset,
                    const std::atomic<bool>* cancel = nullptr, std::atomic<std::uint64_t>* progress = nullptr);
    bool switch_to_replacement();

    std::filesystem::path path_;
    std::uint64_t file_size_ = 0;
    std::uint64_t indexed_bytes_ = 0;
    bool ends_with_newline_ = true;
    enum class Encoding { Bytes, Utf16Le, Utf16Be } encoding_ = Encoding::Bytes; // Windows Installer logs are UTF-16
    std::vector<std::uint64_t> line_offsets_;

    mutable LineCache cache_;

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
                                      std::string* err = nullptr,
                                      std::size_t first_line = 0);

bool try_pretty_print_json(std::string_view line, std::string& pretty_out);

} // namespace hb::log
