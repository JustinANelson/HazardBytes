#include "hb/disk/analysis.hpp"
#include "hb/disk/treemap.hpp"
#include "hb/hash.hpp"
#include "hb/portable.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_map>

namespace hb::disk {
namespace {

std::filesystem::path path_from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string normalize_win_path_lower(std::string_view path_utf8) {
    std::string p = to_lower_ascii(path_utf8);
    std::replace(p.begin(), p.end(), '/', '\\');
    while (p.size() > 3 && p.back() == '\\') {
        p.pop_back();
    }
    return p;
}

std::uint64_t fnv1a_update(std::uint64_t hash, const std::uint8_t* data, std::size_t len) {
    for (std::size_t i = 0; i < len; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool compute_partial_hash(const std::filesystem::path& path, std::uint64_t size, std::uint64_t& out_hash) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    constexpr std::size_t kSample = 4096;
    std::array<std::uint8_t, kSample> buf{};
    std::uint64_t hash = 14695981039346656037ULL;
    hash = fnv1a_update(hash, reinterpret_cast<const std::uint8_t*>(&size), sizeof(size));

    in.read(reinterpret_cast<char*>(buf.data()), kSample);
    const std::streamsize first_read = in.gcount();
    if (first_read <= 0 && size > 0) {
        return false;
    }
    hash = fnv1a_update(hash, buf.data(), static_cast<std::size_t>(first_read));

    if (size > kSample) {
        const std::uint64_t tail_off = size - std::min<std::uint64_t>(kSample, size);
        in.clear();
        in.seekg(static_cast<std::streamoff>(tail_off), std::ios::beg);
        in.read(reinterpret_cast<char*>(buf.data()), kSample);
        const std::streamsize tail_read = in.gcount();
        if (tail_read > 0) {
            hash = fnv1a_update(hash, buf.data(), static_cast<std::size_t>(tail_read));
        }
    }

    out_hash = hash;
    return true;
}

void collect_files_iterative(const ScanTree& tree,
                             std::uint32_t root_id,
                             std::vector<std::uint32_t>& out_files) {
    if (!tree.valid(root_id)) {
        return;
    }
    std::vector<std::uint32_t> stack;
    stack.push_back(root_id);
    while (!stack.empty()) {
        const std::uint32_t cur = stack.back();
        stack.pop_back();
        const Node& n = tree.nodes[cur];
        if (n.is_deleted()) {
            continue;
        }
        if (n.is_dir()) {
            for (std::uint32_t c = n.first_child; c != kInvalidNode; c = tree.nodes[c].next_sibling) {
                if (!tree.nodes[c].is_deleted()) {
                    stack.push_back(c);
                }
            }
        } else {
            out_files.push_back(cur);
        }
    }
}

bool matches_prefix(const std::string& p, std::string_view prefix) {
    if (p == prefix) {
        return true;
    }
    return p.size() > prefix.size() &&
           p.compare(0, prefix.size(), prefix) == 0 &&
           p[prefix.size()] == '\\';
}

} // namespace

bool is_protected_system_path(std::string_view path_utf8) {
    const std::string p = normalize_win_path_lower(path_utf8);
    if (p.empty()) {
        return true;
    }
    // Drive roots ("c:", "c:\")
    if (p.size() <= 3 && p.size() >= 2 && p[1] == ':') {
        return true;
    }
    if (p.size() >= 4 && p[1] == ':' && p[2] == '\\') {
        const std::string rel = p.substr(3); // e.g. "windows\system32"
        static constexpr const char* kProtectedSubtrees[] = {
            "windows",
            "program files",
            "program files (x86)",
            "programdata",
            "$recycle.bin",
            "system volume information",
            "recovery",
        };
        for (const char* sub : kProtectedSubtrees) {
            if (matches_prefix(rel, sub)) {
                return true;
            }
        }
        // Protect the top-level Users directory itself, not files inside user profiles.
        if (rel == "users") {
            return true;
        }
        static constexpr const char* kProtectedRootFiles[] = {
            "pagefile.sys",
            "hiberfil.sys",
            "swapfile.sys",
            "bootmgr",
        };
        for (const char* f : kProtectedRootFiles) {
            if (rel == f) {
                return true;
            }
        }
    }
    return false;
}

std::string format_unix_date(std::uint32_t mtime_unix) {
    if (mtime_unix == 0) {
        return "-";
    }
    const std::time_t t = static_cast<std::time_t>(mtime_unix);
    std::tm tm_buf{};
#ifdef _WIN32
    if (localtime_s(&tm_buf, &t) != 0) {
        return "-";
    }
#else
    if (localtime_r(&t, &tm_buf) == nullptr) {
        return "-";
    }
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                  tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday);
    return std::string(buf);
}

std::vector<FileEntry> compute_top_files(const ScanTree& tree,
                                         std::uint32_t root_id,
                                         std::size_t limit,
                                         std::uint64_t min_age_seconds) {
    std::vector<std::uint32_t> files;
    collect_files_iterative(tree, root_id, files);
    if (min_age_seconds > 0) {
        const auto now_sec = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        const std::uint64_t cutoff = now_sec > min_age_seconds ? (now_sec - min_age_seconds) : 0;
        files.erase(std::remove_if(files.begin(), files.end(), [&](std::uint32_t id) {
                        const std::uint32_t mt = tree.nodes[id].mtime_unix;
                        return mt == 0 || static_cast<std::uint64_t>(mt) > cutoff;
                    }),
                    files.end());
    }
    if (files.empty() || limit == 0) {
        return {};
    }

    const std::size_t take = std::min(files.size(), limit);
    std::partial_sort(files.begin(), files.begin() + static_cast<std::ptrdiff_t>(take), files.end(),
                      [&](std::uint32_t a, std::uint32_t b) {
                          if (tree.nodes[a].size != tree.nodes[b].size) {
                              return tree.nodes[a].size > tree.nodes[b].size;
                          }
                          return a < b;
                      });

    std::vector<FileEntry> out;
    out.reserve(take);
    for (std::size_t i = 0; i < take; ++i) {
        out.push_back(FileEntry{files[i], tree.nodes[files[i]].size, tree.nodes[files[i]].mtime_unix});
    }
    return out;
}

std::vector<ExtensionStat> compute_extension_stats(const ScanTree& tree,
                                                   std::uint32_t root_id) {
    std::vector<std::uint32_t> files;
    collect_files_iterative(tree, root_id, files);

    std::unordered_map<std::string, ExtensionStat> map;
    map.reserve(128);

    for (std::uint32_t id : files) {
        const std::string_view name = tree.name_of(id);
        const std::size_t dot = name.rfind('.');
        std::string key;
        if (dot == std::string_view::npos || dot + 1 >= name.size()) {
            key = "(no ext)";
        } else {
            key = "." + to_lower_ascii(name.substr(dot + 1));
        }
        auto& st = map[key];
        if (st.ext.empty()) {
            st.ext = key;
            st.category = static_cast<std::uint8_t>(classify_extension(name));
        }
        st.total_bytes += tree.nodes[id].size;
        st.file_count += 1;
    }

    std::vector<ExtensionStat> out;
    out.reserve(map.size());
    for (auto& [k, v] : map) {
        (void)k;
        out.push_back(std::move(v));
    }
    std::sort(out.begin(), out.end(), [](const ExtensionStat& a, const ExtensionStat& b) {
        if (a.total_bytes != b.total_bytes) {
            return a.total_bytes > b.total_bytes;
        }
        return a.ext < b.ext;
    });
    return out;
}

std::string sha256_file_hex(const std::filesystem::path& path,
                            std::atomic<bool>* cancel_flag) {
    return hb::sha256_file_hex(path, cancel_flag);
}

std::vector<DuplicateGroup> find_duplicates_sync(const ScanTree& tree,
                                                 std::uint32_t root_id,
                                                 std::uint64_t min_size_bytes,
                                                 std::atomic<bool>* cancel_flag,
                                                 DuplicateScanProgress* progress) {
    std::vector<DuplicateGroup> groups;
    if (!tree.valid(root_id)) {
        if (progress != nullptr) progress->done.store(true, std::memory_order_relaxed);
        return groups;
    }

    // Stage 1: Group by exact file size.
    if (progress != nullptr) progress->stage.store(1, std::memory_order_relaxed);
    std::vector<std::uint32_t> files;
    collect_files_iterative(tree, root_id, files);

    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> by_size;
    for (std::uint32_t id : files) {
        const std::uint64_t sz = tree.nodes[id].size;
        if (sz >= min_size_bytes) {
            by_size[sz].push_back(id);
        }
    }

    std::vector<std::pair<std::uint64_t, std::vector<std::uint32_t>>> size_buckets;
    std::uint64_t candidate_count = 0;
    for (auto& [sz, ids] : by_size) {
        if (ids.size() >= 2) {
            candidate_count += ids.size();
            size_buckets.emplace_back(sz, std::move(ids));
        }
    }
    if (progress != nullptr) progress->candidates.store(candidate_count, std::memory_order_relaxed);

    // Stage 2: Partial hash (first 4 KB + last 4 KB).
    if (progress != nullptr) progress->stage.store(2, std::memory_order_relaxed);
    std::vector<std::pair<std::uint64_t, std::vector<std::uint32_t>>> partial_buckets;
    std::uint64_t hashed_count = 0;

    for (auto& [sz, ids] : size_buckets) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            if (progress != nullptr) progress->cancelled.store(true, std::memory_order_relaxed);
            break;
        }
        std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> by_partial;
        for (std::uint32_t id : ids) {
            if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
                break;
            }
            std::uint64_t ph = 0;
            if (compute_partial_hash(path_from_utf8(tree.full_path(id)), sz, ph)) {
                by_partial[ph].push_back(id);
            }
            ++hashed_count;
            if (progress != nullptr && (hashed_count % 16u == 0)) {
                progress->hashed.store(hashed_count, std::memory_order_relaxed);
            }
        }
        for (auto& [ph, pids] : by_partial) {
            (void)ph;
            if (pids.size() >= 2) {
                partial_buckets.emplace_back(sz, std::move(pids));
            }
        }
    }
    if (progress != nullptr) progress->hashed.store(hashed_count, std::memory_order_relaxed);

    // Stage 3: Full streaming SHA-256 verification.
    if (progress != nullptr) progress->stage.store(3, std::memory_order_relaxed);
    std::uint64_t total_wasted = 0;
    std::uint64_t found_groups = 0;

    for (auto& [sz, ids] : partial_buckets) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            if (progress != nullptr) progress->cancelled.store(true, std::memory_order_relaxed);
            break;
        }
        std::unordered_map<std::string, std::vector<std::uint32_t>> by_sha;
        for (std::uint32_t id : ids) {
            if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
                break;
            }
            std::string hex = sha256_file_hex(path_from_utf8(tree.full_path(id)), cancel_flag);
            if (!hex.empty()) {
                by_sha[std::move(hex)].push_back(id);
            }
        }
        for (auto& [hex, sids] : by_sha) {
            if (sids.size() >= 2) {
                DuplicateGroup g{};
                g.file_size = sz;
                g.sha256_hex = hex;
                g.node_ids = std::move(sids);
                total_wasted += g.wasted_bytes();
                ++found_groups;
                groups.push_back(std::move(g));
            }
        }
        if (progress != nullptr) {
            progress->groups_found.store(found_groups, std::memory_order_relaxed);
            progress->wasted_bytes.store(total_wasted, std::memory_order_relaxed);
        }
    }

    std::sort(groups.begin(), groups.end(), [](const DuplicateGroup& a, const DuplicateGroup& b) {
        if (a.wasted_bytes() != b.wasted_bytes()) {
            return a.wasted_bytes() > b.wasted_bytes();
        }
        return a.file_size > b.file_size;
    });

    if (progress != nullptr) {
        progress->groups_found.store(groups.size(), std::memory_order_relaxed);
        progress->wasted_bytes.store(total_wasted, std::memory_order_relaxed);
        progress->done.store(true, std::memory_order_relaxed);
    }
    return groups;
}

DuplicateScanner::~DuplicateScanner() {
    cancel();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void DuplicateScanner::start(std::shared_ptr<const ScanTree> tree,
                             std::uint32_t root_id,
                             std::uint64_t min_size_bytes) {
    cancel();
    if (worker_.joinable()) {
        worker_.join();
    }
    cancel_flag_.store(false, std::memory_order_relaxed);
    progress_.reset();
    running_.store(true, std::memory_order_release);

    worker_ = std::thread([this, tree = std::move(tree), root_id, min_size_bytes]() {
        std::vector<DuplicateGroup> groups;
        if (tree) {
            groups = find_duplicates_sync(*tree, root_id, min_size_bytes, &cancel_flag_, &progress_);
        }
        {
            std::lock_guard<std::mutex> lock(result_mutex_);
            result_ = std::move(groups);
        }
        generation_.fetch_add(1, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    });
}

void DuplicateScanner::cancel() {
    cancel_flag_.store(true, std::memory_order_relaxed);
}

DuplicateScanSnapshot DuplicateScanner::snapshot_progress() const {
    DuplicateScanSnapshot s{};
    s.stage = progress_.stage.load(std::memory_order_relaxed);
    s.candidates = progress_.candidates.load(std::memory_order_relaxed);
    s.hashed = progress_.hashed.load(std::memory_order_relaxed);
    s.groups_found = progress_.groups_found.load(std::memory_order_relaxed);
    s.wasted_bytes = progress_.wasted_bytes.load(std::memory_order_relaxed);
    s.running = running_.load(std::memory_order_acquire);
    s.done = progress_.done.load(std::memory_order_relaxed);
    s.cancelled = progress_.cancelled.load(std::memory_order_relaxed);
    return s;
}

std::vector<DuplicateGroup> DuplicateScanner::result() const {
    std::lock_guard<std::mutex> lock(result_mutex_);
    return result_;
}

void DuplicateScanner::clear() {
    cancel();
    if (worker_.joinable()) {
        worker_.join();
    }
    progress_.reset();
    std::lock_guard<std::mutex> lock(result_mutex_);
    result_.clear();
}

std::string csv_escape(std::string_view s) {
    bool needs_quotes = false;
    for (char ch : s) {
        if (ch == ',' || ch == '"' || ch == '\n' || ch == '\r') {
            needs_quotes = true;
            break;
        }
    }
    if (!needs_quotes) {
        return std::string(s);
    }
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char ch : s) {
        if (ch == '"') {
            out.push_back('"');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

bool export_folder_csv(const ScanTree& tree, std::uint32_t root_id, const std::filesystem::path& out_path) {
    if (!tree.valid(root_id)) {
        return false;
    }
    std::ofstream out(out_path, std::ios::binary);
    if (!out) {
        return false;
    }
    out << "Name,Type,SizeBytes,SizeFormatted,Files,Folders,Percent,FullPath\n";
    const std::uint64_t parent_sz = tree.nodes[root_id].size;
    for (std::uint32_t id : tree.children_of(root_id)) {
        const auto& n = tree.nodes[id];
        const double pct = parent_sz > 0 ? (100.0 * static_cast<double>(n.size) / static_cast<double>(parent_sz)) : 0.0;
        out << csv_escape(tree.name_of(id)) << ','
            << (n.is_dir() ? "Folder" : "File") << ','
            << n.size << ','
            << csv_escape(hb::format_bytes(n.size)) << ','
            << n.file_count << ','
            << n.dir_count << ','
            << std::fixed << std::setprecision(2) << pct << ','
            << csv_escape(tree.full_path(id)) << '\n';
    }
    return static_cast<bool>(out);
}

bool export_top_files_csv(const ScanTree& tree, const std::vector<FileEntry>& files, const std::filesystem::path& out_path) {
    std::ofstream out(out_path, std::ios::binary);
    if (!out) {
        return false;
    }
    out << "Name,SizeBytes,SizeFormatted,FullPath\n";
    for (const auto& fe : files) {
        if (!tree.valid(fe.node_id) || tree.nodes[fe.node_id].is_deleted()) {
            continue;
        }
        out << csv_escape(tree.name_of(fe.node_id)) << ','
            << fe.size << ','
            << csv_escape(hb::format_bytes(fe.size)) << ','
            << csv_escape(tree.full_path(fe.node_id)) << '\n';
    }
    return static_cast<bool>(out);
}

bool export_extensions_csv(const std::vector<ExtensionStat>& stats, std::uint64_t total_bytes, const std::filesystem::path& out_path) {
    std::ofstream out(out_path, std::ios::binary);
    if (!out) {
        return false;
    }
    out << "Extension,TotalBytes,TotalFormatted,FileCount,Percent\n";
    for (const auto& st : stats) {
        const double pct = total_bytes > 0 ? (100.0 * static_cast<double>(st.total_bytes) / static_cast<double>(total_bytes)) : 0.0;
        out << csv_escape(st.ext) << ','
            << st.total_bytes << ','
            << csv_escape(hb::format_bytes(st.total_bytes)) << ','
            << st.file_count << ','
            << std::fixed << std::setprecision(2) << pct << '\n';
    }
    return static_cast<bool>(out);
}

} // namespace hb::disk
