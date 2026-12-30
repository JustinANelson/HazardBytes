#include "hb/log/log_reader.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <regex>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace hb::log {
namespace {

constexpr std::size_t kIndexChunkBytes = 1024 * 1024; // 1 MB
constexpr std::size_t kCacheBytes = 128 * 1024;       // 128 KB

bool contains_substr(std::string_view hay, std::string_view needle, bool case_sensitive) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
    if (case_sensitive) return hay.find(needle) != std::string_view::npos;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(hay[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

bool is_word_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

bool match_word_token(std::string_view hay, std::string_view needle, bool case_sensitive) {
    if (needle.empty() || hay.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        if (i > 0 && is_word_char(hay[i - 1])) continue;
        if (i + needle.size() < hay.size() && is_word_char(hay[i + needle.size()])) continue;
        bool ok = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            const char a = hay[i + j];
            const char b = needle[j];
            if (case_sensitive ? (a != b)
                               : (std::tolower(static_cast<unsigned char>(a)) !=
                                  std::tolower(static_cast<unsigned char>(b)))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

bool match_pipe_pattern(std::string_view line, std::string_view pattern, bool case_sensitive) {
    std::size_t pos = 0;
    while (pos <= pattern.size()) {
        const std::size_t bar = pattern.find('|', pos);
        const std::string_view tok = (bar == std::string_view::npos)
                                         ? pattern.substr(pos)
                                         : pattern.substr(pos, bar - pos);
        if (!tok.empty() && match_word_token(line, tok, case_sensitive)) return true;
        if (bar == std::string_view::npos) break;
        pos = bar + 1;
    }
    return false;
}

// Lightweight recursive JSON parser/pretty-printer (validates balanced JSON).
struct JsonPrinter {
    std::string_view s;
    std::size_t i = 0;
    std::string out;

    void skip_ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    }
    void indent(int depth) {
        out.append(static_cast<std::size_t>(depth * 2), ' ');
    }
    bool parse_string() {
        if (i >= s.size() || s[i] != '"') return false;
        out.push_back(s[i++]);
        while (i < s.size()) {
            const char c = s[i++];
            out.push_back(c);
            if (c == '\\') {
                if (i >= s.size()) return false;
                out.push_back(s[i++]);
            } else if (c == '"') {
                return true;
            }
        }
        return false;
    }
    bool parse_number() {
        const std::size_t start = i;
        if (i < s.size() && s[i] == '-') ++i;
        if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        if (i < s.size() && s[i] == '.') {
            ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return false;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
        }
        out.append(s.substr(start, i - start));
        return true;
    }
    bool parse_literal(std::string_view lit) {
        if (s.substr(i, lit.size()) != lit) return false;
        out.append(lit);
        i += lit.size();
        return true;
    }
    bool parse_value(int depth) {
        if (depth > 32) return false;
        skip_ws();
        if (i >= s.size()) return false;
        const char c = s[i];
        if (c == '"') return parse_string();
        if (c == '{') return parse_object(depth);
        if (c == '[') return parse_array(depth);
        if (c == 't') return parse_literal("true");
        if (c == 'f') return parse_literal("false");
        if (c == 'n') return parse_literal("null");
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_number();
        return false;
    }
    bool parse_object(int depth) {
        ++i;
        out.push_back('{');
        skip_ws();
        if (i < s.size() && s[i] == '}') { ++i; out.push_back('}'); return true; }
        out.push_back('\n');
        bool first = true;
        while (i < s.size()) {
            if (!first) out.append(",\n");
            first = false;
            skip_ws();
            indent(depth + 1);
            if (!parse_string()) return false;
            skip_ws();
            if (i >= s.size() || s[i] != ':') return false;
            ++i;
            out.append(": ");
            if (!parse_value(depth + 1)) return false;
            skip_ws();
            if (i < s.size() && s[i] == ',') { ++i; continue; }
            if (i < s.size() && s[i] == '}') {
                ++i;
                out.push_back('\n');
                indent(depth);
                out.push_back('}');
                return true;
            }
            return false;
        }
        return false;
    }
    bool parse_array(int depth) {
        ++i;
        out.push_back('[');
        skip_ws();
        if (i < s.size() && s[i] == ']') { ++i; out.push_back(']'); return true; }
        out.push_back('\n');
        bool first = true;
        while (i < s.size()) {
            if (!first) out.append(",\n");
            first = false;
            indent(depth + 1);
            if (!parse_value(depth + 1)) return false;
            skip_ws();
            if (i < s.size() && s[i] == ',') { ++i; continue; }
            if (i < s.size() && s[i] == ']') {
                ++i;
                out.push_back('\n');
                indent(depth);
                out.push_back(']');
                return true;
            }
            return false;
        }
        return false;
    }
};

// std::regex uses stack space for every character and can take quadratic time, so one very long line
// would freeze or end the app. Long lines are searched in overlapping pieces instead; a single match can
// then be at most kOverlap characters long there.
bool search_pieces(const std::string& line, const std::regex& re, const std::atomic<bool>* cancel) {
    constexpr std::size_t kPiece = 1024, kOverlap = 256;
    for (std::size_t at = 0;; at += kPiece - kOverlap) {
        if (cancel && cancel->load(std::memory_order_relaxed)) return false;
        const std::size_t end = std::min(line.size(), at + kPiece);
        auto flags = std::regex_constants::match_default;
        if (at > 0) flags |= std::regex_constants::match_prev_avail | std::regex_constants::match_not_bol;
        if (end < line.size()) flags |= std::regex_constants::match_not_eol;
        const auto from = line.begin();
        if (std::regex_search(from + static_cast<std::ptrdiff_t>(at), from + static_cast<std::ptrdiff_t>(end), re, flags)) return true;
        if (end == line.size()) return false;
    }
}

} // namespace

LogFile::~LogFile() {
    close();
}

bool LogFile::open(const std::filesystem::path& path, std::string* err) {
    close();
#ifdef _WIN32
    HANDLE h = CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = "Unable to open log file (error " + std::to_string(GetLastError()) + ").";
        return false;
    }
    handle_ = h;
#else
    fd_ = ::open(path.c_str(), O_RDONLY);
    if (fd_ < 0) {
        if (err) *err = "Unable to open log file.";
        return false;
    }
#endif
    path_ = path;
    file_size_ = query_disk_size();
    index_from(0, true);
    first_bytes_ = read_first_bytes();
    return true;
}

std::vector<std::uint8_t> LogFile::read_first_bytes() const {
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(std::min<std::uint64_t>(file_size_, 256)));
    std::size_t got = 0;
    read_at(0, bytes.data(), bytes.size(), got);
    bytes.resize(got);
    return bytes;
}

void LogFile::close() {
#ifdef _WIN32
    if (handle_) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
    path_.clear();
    file_size_ = 0;
    indexed_bytes_ = 0;
    ends_with_newline_ = true;
    line_offsets_.clear();
    cache_buf_.clear();
    cache_start_ = 0;
}

bool LogFile::is_open() const {
#ifdef _WIN32
    return handle_ != nullptr;
#else
    return fd_ >= 0;
#endif
}

std::uint64_t LogFile::query_disk_size() const {
#ifdef _WIN32
    if (!handle_) return 0;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(static_cast<HANDLE>(handle_), &sz) || sz.QuadPart < 0) return 0;
    return static_cast<std::uint64_t>(sz.QuadPart);
#else
    if (fd_ < 0) return 0;
    struct stat st{};
    if (fstat(fd_, &st) != 0 || st.st_size < 0) return 0;
    return static_cast<std::uint64_t>(st.st_size);
#endif
}

bool LogFile::read_at(std::uint64_t offset, std::uint8_t* dst, std::size_t count, std::size_t& bytes_read) const {
    bytes_read = 0;
    if (count == 0) return true;
#ifdef _WIN32
    if (!handle_) return false;
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(static_cast<HANDLE>(handle_), li, nullptr, FILE_BEGIN)) return false;
    DWORD got = 0;
    if (!ReadFile(static_cast<HANDLE>(handle_), dst, static_cast<DWORD>(count), &got, nullptr)) return false;
    bytes_read = got;
    return true;
#else
    if (fd_ < 0) return false;
    const ssize_t got = ::pread(fd_, dst, count, static_cast<off_t>(offset));
    if (got < 0) return false;
    bytes_read = static_cast<std::size_t>(got);
    return true;
#endif
}

void LogFile::index_from(std::uint64_t start_offset, bool reset) {
    if (reset) {
        line_offsets_.clear();
        ends_with_newline_ = true;
        indexed_bytes_ = 0;
        cache_buf_.clear();
        cache_start_ = 0;
    }
    const std::uint64_t target_size = file_size_;
    if (target_size == 0) return;

    std::vector<std::uint8_t> buf(std::min<std::size_t>(kIndexChunkBytes, static_cast<std::size_t>(target_size - start_offset)));
    std::uint64_t pos = start_offset;
    while (pos < target_size) {
        const std::size_t want = static_cast<std::size_t>(
            std::min<std::uint64_t>(buf.size(), target_size - pos));
        std::size_t got = 0;
        if (!read_at(pos, buf.data(), want, got) || got == 0) break;

        for (std::size_t i = 0; i < got; ++i) {
            if (ends_with_newline_) {
                line_offsets_.push_back(pos + i);
                ends_with_newline_ = false;
            }
            if (buf[i] == '\n') {
                ends_with_newline_ = true;
            }
        }
        pos += got;
    }
    indexed_bytes_ = pos;
}

bool LogFile::check_for_updates(bool& truncated_out) {
    truncated_out = false;
    if (!is_open()) return false;
    const std::uint64_t disk_sz = query_disk_size();
    if (disk_sz == file_size_) return false;

    const std::uint64_t prev_end = indexed_bytes_;
    const auto before = std::move(first_bytes_);
    const bool shrunk = disk_sz < file_size_;
    file_size_ = disk_sz;
    first_bytes_ = read_first_bytes();
    // A log that was started over can already be longer than the old one. Its beginning gives it away.
    if (shrunk || first_bytes_.size() < before.size() || !std::equal(before.begin(), before.end(), first_bytes_.begin())) {
        truncated_out = true;
        index_from(0, true);
        return true;
    }
    cache_buf_.clear();
    index_from(prev_end, false);
    return true;
}

std::string LogFile::read_line(std::size_t line_idx, std::size_t max_bytes) const {
    if (!is_open() || line_idx >= line_offsets_.size()) return {};
    const std::uint64_t start = line_offsets_[line_idx];
    const std::uint64_t raw_end = (line_idx + 1 < line_offsets_.size())
                                      ? line_offsets_[line_idx + 1]
                                      : file_size_;
    if (raw_end <= start) return {};
    std::uint64_t len = std::min<std::uint64_t>(raw_end - start, max_bytes);

    // Serve from sliding cache when covered
    if (start < cache_start_ || start + len > cache_start_ + cache_buf_.size()) {
        const std::size_t fetch = static_cast<std::size_t>(
            std::min<std::uint64_t>(std::max<std::size_t>(kCacheBytes, static_cast<std::size_t>(len)),
                                    file_size_ - start));
        cache_buf_.resize(fetch);
        std::size_t got = 0;
        read_at(start, cache_buf_.data(), fetch, got);
        cache_buf_.resize(got);
        cache_start_ = start;
    }

    const std::size_t rel = static_cast<std::size_t>(start - cache_start_);
    if (rel >= cache_buf_.size()) return {};
    std::size_t avail = std::min<std::size_t>(static_cast<std::size_t>(len), cache_buf_.size() - rel);
    while (avail > 0 && (cache_buf_[rel + avail - 1] == '\n' || cache_buf_[rel + avail - 1] == '\r')) {
        --avail;
    }
    return std::string(reinterpret_cast<const char*>(cache_buf_.data() + rel), avail);
}

std::vector<HighlightRule> default_highlight_rules() {
    return {
        {"ERROR", "ERROR|FATAL|CRIT|EXCEPTION|PANIC", false, true, 0xEB5757FFu},
        {"WARN",  "WARN|WARNING",                     false, true, 0xF5A623FFu},
        {"INFO",  "INFO",                             false, true, 0x4ADE80FFu},
        {"DEBUG", "DEBUG|TRACE",                      false, true, 0x94A3B8FFu},
    };
}

int match_highlight_rule(std::string_view line, const std::vector<HighlightRule>& rules) {
    for (std::size_t i = 0; i < rules.size(); ++i) {
        if (!rules[i].enabled) continue;
        if (match_pipe_pattern(line, rules[i].pattern, rules[i].case_sensitive)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::vector<std::size_t> filter_lines(const LogFile& file,
                                      std::string_view query,
                                      bool case_sensitive,
                                      bool use_regex,
                                      std::atomic<bool>* cancel,
                                      std::string* err) {
    std::vector<std::size_t> matches;
    if (!file.is_open() || query.empty()) return matches;

    std::regex re;
    if (use_regex) {
        try {
            auto flags = std::regex::ECMAScript;
            if (!case_sensitive) flags |= std::regex::icase;
            re.assign(std::string(query), flags);
        } catch (const std::regex_error& ex) {
            if (err) *err = std::string("Invalid regex: ") + ex.what();
            return matches;
        }
    }

    const std::size_t total = file.line_count();
    for (std::size_t i = 0; i < total; ++i) {
        if (cancel && cancel->load(std::memory_order_relaxed)) break;
        const std::string line = file.read_line(i);
        const bool hit = use_regex ? search_pieces(line, re, cancel)
                                   : contains_substr(line, query, case_sensitive);
        if (hit) matches.push_back(i);
    }
    return matches;
}

bool try_pretty_print_json(std::string_view line, std::string& pretty_out) {
    pretty_out.clear();
    std::size_t pos = line.find_first_of("{[");
    while (pos != std::string_view::npos) {
        JsonPrinter p{line.substr(pos), 0, {}};
        if (p.parse_value(0)) {
            if (p.out.find('\n') != std::string::npos || p.s[0] == '{' || p.s[0] == '[') {
                pretty_out = std::move(p.out);
                return true;
            }
        }
        pos = line.find_first_of("{[", pos + 1);
    }
    return false;
}

} // namespace hb::log
