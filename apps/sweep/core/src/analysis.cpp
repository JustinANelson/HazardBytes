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
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#    define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000
#  endif
#  ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#    define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000
#  endif
#  ifndef FILE_FLAG_OPEN_NO_RECALL
#    define FILE_FLAG_OPEN_NO_RECALL 0x00100000
#  endif
#endif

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

bool is_cloud_placeholder_file(const std::filesystem::path& path) {
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    return (attrs & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS |
                     FILE_ATTRIBUTE_RECALL_ON_OPEN |
                     FILE_ATTRIBUTE_OFFLINE)) != 0;
#else
    (void)path;
    return false;
#endif
}

struct FileUniqueKey {
    std::uint32_t vol = 0;
    std::uint64_t idx = 0;
    bool operator==(const FileUniqueKey& o) const noexcept { return vol == o.vol && idx == o.idx; }
};

struct FileUniqueKeyHash {
    std::size_t operator()(const FileUniqueKey& k) const noexcept {
        return std::hash<std::uint64_t>{}(k.idx ^ (static_cast<std::uint64_t>(k.vol) << 32));
    }
};

bool get_file_unique_id(const std::filesystem::path& path, FileUniqueKey& out) {
#ifdef _WIN32
    HANDLE h = CreateFileW(path.c_str(), 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const BOOL ok = GetFileInformationByHandle(h, &info);
    CloseHandle(h);
    if (!ok) return false;
    out.vol = info.dwVolumeSerialNumber;
    out.idx = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return true;
#else
    (void)path; (void)out;
    return false;
#endif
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
        // ... and each profile folder as a whole (Users\\name).
        if (matches_prefix(rel, "users") && rel.find('\\', 6) == std::string::npos) {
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
        if (tree.nodes[id].is_cloud_placeholder()) {
            continue;
        }
        const std::uint64_t sz = tree.nodes[id].size;
        if (sz >= min_size_bytes) {
            by_size[sz].push_back(id);
        }
    }

    // Deduplicate NTFS hardlinks & skip OneDrive cloud-only placeholders before hashing.
    std::vector<std::pair<std::uint64_t, std::vector<std::uint32_t>>> size_buckets;
    std::uint64_t candidate_count = 0;
    std::unordered_set<FileUniqueKey, FileUniqueKeyHash> seen_file_ids;
    for (auto& [sz, ids] : by_size) {
        if (ids.size() < 2) continue;
        std::vector<std::uint32_t> unique_ids;
        unique_ids.reserve(ids.size());
        for (std::uint32_t id : ids) {
            const auto p = path_from_utf8(tree.full_path(id));
            if (is_cloud_placeholder_file(p)) continue;
            FileUniqueKey key{};
            if (get_file_unique_id(p, key)) {
                if (!seen_file_ids.insert(key).second) {
                    continue; // Hardlink to an already-seen physical file; not a duplicate copy.
                }
            }
            unique_ids.push_back(id);
        }
        if (unique_ids.size() >= 2) {
            candidate_count += unique_ids.size();
            size_buckets.emplace_back(sz, std::move(unique_ids));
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

bool save_dir_snapshot(const ScanTree& tree,
                       const std::filesystem::path& out_path,
                       std::uint64_t min_dir_bytes) {
    if (tree.nodes.empty()) {
        return false;
    }
    std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(tree.nodes.size()); ++i) {
        const auto& n = tree.nodes[i];
        if (!n.is_dir() || n.is_deleted() || n.size < min_dir_bytes) {
            continue;
        }
        out << n.size << '\t' << tree.full_path(i) << '\n';
    }
    out.flush();
    return static_cast<bool>(out);
}

std::vector<FolderGrowth> diff_with_snapshot(const ScanTree& current_tree,
                                             const std::filesystem::path& old_snapshot_path,
                                             std::size_t limit) {
    std::ifstream in(old_snapshot_path, std::ios::binary);
    if (!in || current_tree.nodes.empty()) {
        return {};
    }

    std::unordered_map<std::string, std::uint64_t> old_sizes;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        try {
            const std::uint64_t sz = std::stoull(line.substr(0, tab));
            old_sizes[to_lower_ascii(line.substr(tab + 1))] = sz;
        } catch (...) {
            continue;
        }
    }

    std::vector<FolderGrowth> out;
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(current_tree.nodes.size()); ++i) {
        const auto& n = current_tree.nodes[i];
        if (!n.is_dir() || n.is_deleted()) continue;
        const std::string fp = current_tree.full_path(i);
        const std::string key = to_lower_ascii(fp);
        const auto it = old_sizes.find(key);
        const std::uint64_t old_sz = (it != old_sizes.end()) ? it->second : 0;
        const std::int64_t delta = static_cast<std::int64_t>(n.size) - static_cast<std::int64_t>(old_sz);
        if (delta != 0 && (n.size >= 1024ULL * 1024ULL || old_sz >= 1024ULL * 1024ULL)) {
            out.push_back(FolderGrowth{fp, delta, old_sz, n.size});
        }
    }

    std::sort(out.begin(), out.end(), [](const FolderGrowth& a, const FolderGrowth& b) {
        if (a.delta_bytes != b.delta_bytes) return a.delta_bytes > b.delta_bytes;
        return a.new_bytes > b.new_bytes;
    });
    if (out.size() > limit) out.resize(limit);
    return out;
}

#ifdef _WIN32
namespace {

std::string reg_wide_to_utf8(const wchar_t* wstr) {
    if (wstr == nullptr || *wstr == L'\0') return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

std::string read_reg_string(HKEY hKey, const wchar_t* value_name) {
    wchar_t buf[1024]{};
    DWORD bytes = sizeof(buf) - sizeof(wchar_t);
    DWORD type = 0;
    if (RegQueryValueExW(hKey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        return reg_wide_to_utf8(buf);
    }
    return {};
}

DWORD read_reg_dword(HKEY hKey, const wchar_t* value_name) {
    DWORD val = 0;
    DWORD bytes = sizeof(val);
    DWORD type = 0;
    if (RegQueryValueExW(hKey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &bytes) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        return val;
    }
    return 0;
}

void scan_uninstall_key(HKEY root, const wchar_t* subkey, std::set<std::string>& seen, std::vector<InstalledApp>& out) {
    HKEY hRoot = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hRoot) != ERROR_SUCCESS) return;
    DWORD idx = 0;
    wchar_t child_name[512];
    while (true) {
        DWORD name_len = static_cast<DWORD>(std::size(child_name));
        if (RegEnumKeyExW(hRoot, idx++, child_name, &name_len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
            break;
        }
        HKEY hApp = nullptr;
        if (RegOpenKeyExW(hRoot, child_name, 0, KEY_READ, &hApp) != ERROR_SUCCESS) continue;
        if (read_reg_dword(hApp, L"SystemComponent") == 1) {
            RegCloseKey(hApp);
            continue;
        }
        std::string display_name = read_reg_string(hApp, L"DisplayName");
        if (!display_name.empty()) {
            InstalledApp app{};
            app.name = std::move(display_name);
            app.publisher = read_reg_string(hApp, L"Publisher");
            app.version = read_reg_string(hApp, L"DisplayVersion");
            app.install_date = read_reg_string(hApp, L"InstallDate");
            app.install_location = read_reg_string(hApp, L"InstallLocation");
            const DWORD size_kb = read_reg_dword(hApp, L"EstimatedSize");
            app.estimated_bytes = static_cast<std::uint64_t>(size_kb) * 1024ULL;
            if (app.install_date.size() == 8) {
                app.install_date = app.install_date.substr(0, 4) + "-" +
                                   app.install_date.substr(4, 2) + "-" +
                                   app.install_date.substr(6, 2);
            }
            const std::string dedup_key = to_lower_ascii(app.name) + "|" + to_lower_ascii(app.version);
            if (seen.insert(dedup_key).second) {
                out.push_back(std::move(app));
            }
        }
        RegCloseKey(hApp);
    }
    RegCloseKey(hRoot);
}

} // namespace
#endif

std::vector<InstalledApp> enumerate_installed_apps() {
    std::vector<InstalledApp> out;
#ifdef _WIN32
    std::set<std::string> seen;
    scan_uninstall_key(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall", seen, out);
    scan_uninstall_key(HKEY_LOCAL_MACHINE, L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall", seen, out);
    scan_uninstall_key(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall", seen, out);
    std::sort(out.begin(), out.end(), [](const InstalledApp& a, const InstalledApp& b) {
        if (a.estimated_bytes != b.estimated_bytes) return a.estimated_bytes > b.estimated_bytes;
        return a.name < b.name;
    });
#endif
    return out;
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
