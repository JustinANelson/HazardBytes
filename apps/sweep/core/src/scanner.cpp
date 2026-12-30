#include "hb/disk/scanner.hpp"
#include "hb/files.hpp"
#include "hb/disk/ntfs_mft.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>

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
#endif

namespace hb::disk {
namespace {

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

#ifdef _WIN32

std::string wide_to_utf8(const wchar_t* wstr, int len = -1) {
    if (wstr == nullptr || len == 0) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, len, out.data(), needed, nullptr, nullptr);
    if (len < 0 && !out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

std::wstring utf8_to_wide(const std::string& str) {
    if (str.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), out.data(), needed);
    return out;
}

std::wstring normalize_root_w(const std::string& root_utf8) {
    std::wstring w = utf8_to_wide(root_utf8);
    std::replace(w.begin(), w.end(), L'/', L'\\');
    while (w.size() > 3 && w.back() == L'\\') {
        w.pop_back();
    }
    if (w.size() == 2 && w[1] == L':') {
        w.push_back(L'\\');
    }
    return w;
}

std::wstring make_extended_pattern(const std::wstring& dir) {
    std::wstring p = dir;
    const bool already_ext = p.rfind(L"\\\\?\\", 0) == 0 || p.rfind(L"\\\\.\\", 0) == 0;
    if (!already_ext) {
        if (p.rfind(L"\\\\", 0) == 0) {
            p = L"\\\\?\\UNC\\" + p.substr(2);
        } else {
            p = L"\\\\?\\" + p;
        }
    }
    if (!p.empty() && p.back() != L'\\') {
        p.push_back(L'\\');
    }
    p.push_back(L'*');
    return p;
}

std::uint32_t filetime_to_unix_sec(const FILETIME& ft) {
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr std::uint64_t kEpochDiff = 116444736000000000ULL;
    if (uli.QuadPart <= kEpochDiff) {
        return 0;
    }
    const std::uint64_t sec = (uli.QuadPart - kEpochDiff) / 10000000ULL;
    return sec > 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<std::uint32_t>(sec);
}

struct ChildRecord {
    std::string name;
    std::uint64_t size = 0;
    bool is_dir = false;
    std::uint16_t flags = 0;
    std::uint32_t mtime_unix = 0;
};

struct DirWorkItem {
    std::uint32_t node_id = 0;
    std::wstring path;
};

struct DirScanResult {
    std::uint32_t parent_id = 0;
    std::vector<ChildRecord> entries;
    std::vector<std::wstring> subdir_paths;
    std::uint64_t bytes = 0;
    std::uint64_t files = 0;
    std::uint64_t dirs = 0;
    bool access_denied = false;
};

DirScanResult scan_single_dir_win32(const std::wstring& dir_path, bool use_allocated_size) {
    DirScanResult res{};
    WIN32_FIND_DATAW ffd{};
    const std::wstring pattern = make_extended_pattern(dir_path);

    HANDLE hFind = FindFirstFileExW(
        pattern.c_str(),
        FindExInfoBasic,
        &ffd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);

    if (hFind == INVALID_HANDLE_VALUE) {
        res.access_denied = true;
        return res;
    }

    do {
        const wchar_t* name = ffd.cFileName;
        if (name[0] == L'.' && (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0'))) {
            continue;
        }

        const bool is_dir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const bool is_reparse = (ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

        ChildRecord rec{};
        rec.name = wide_to_utf8(name);
        rec.is_dir = is_dir;
        rec.flags = is_reparse ? kFlagReparse : 0;
        rec.mtime_unix = filetime_to_unix_sec(ffd.ftLastWriteTime);

        if (is_dir) {
            if (!is_reparse) {
                std::wstring child_path = dir_path;
                if (!child_path.empty() && child_path.back() != L'\\') {
                    child_path.push_back(L'\\');
                }
                child_path += name;
                res.subdir_paths.push_back(std::move(child_path));
            }
            res.dirs += 1;
        } else {
            const DWORD attrs = ffd.dwFileAttributes;
            const bool is_cloud = (attrs & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS |
                                            FILE_ATTRIBUTE_RECALL_ON_OPEN |
                                            FILE_ATTRIBUTE_OFFLINE)) != 0;
            if (is_cloud) {
                rec.flags |= kFlagCloudPlaceholder;
                rec.size = 0; // Do not inflate local disk usage with cloud-only placeholders.
            } else {
                ULARGE_INTEGER sz{};
                if (use_allocated_size) {
                    std::wstring fp = dir_path;
                    if (!fp.empty() && fp.back() != L'\\') fp.push_back(L'\\');
                    fp += name;
                    DWORD hi = 0;
                    const DWORD lo = GetCompressedFileSizeW(fp.c_str(), &hi);
                    if (lo != INVALID_FILE_SIZE || GetLastError() == NO_ERROR) {
                        sz.LowPart = lo;
                        sz.HighPart = hi;
                    } else {
                        sz.LowPart = ffd.nFileSizeLow;
                        sz.HighPart = ffd.nFileSizeHigh;
                    }
                } else {
                    sz.LowPart = ffd.nFileSizeLow;
                    sz.HighPart = ffd.nFileSizeHigh;
                }
                rec.size = sz.QuadPart;
                res.bytes += rec.size;
            }
            res.files += 1;
        }
        res.entries.push_back(std::move(rec));
    } while (FindNextFileW(hFind, &ffd) != 0);

    FindClose(hFind);
    return res;
}

#endif // _WIN32

} // namespace

std::vector<DriveInfo> list_drives() {
    std::vector<DriveInfo> drives;
#ifdef _WIN32
    wchar_t buffer[512]{};
    const DWORD len = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(buffer) - 1), buffer);
    if (len == 0) {
        return drives;
    }

    const wchar_t* p = buffer;
    while (*p != L'\0') {
        DriveInfo info{};
        info.root = wide_to_utf8(p);

        ULARGE_INTEGER free_avail{};
        ULARGE_INTEGER total{};
        ULARGE_INTEGER total_free{};
        if (GetDiskFreeSpaceExW(p, &free_avail, &total, &total_free)) {
            info.total_bytes = total.QuadPart;
            info.free_bytes = free_avail.QuadPart;
        }

        wchar_t vol_name[MAX_PATH]{};
        if (GetVolumeInformationW(p, vol_name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0)) {
            info.label = wide_to_utf8(vol_name);
        }

        if (info.total_bytes > 0) {
            drives.push_back(std::move(info));
        }

        while (*p != L'\0') {
            ++p;
        }
        ++p;
    }
#else
    DriveInfo root{};
    root.root = "/";
    std::error_code ec;
    auto sp = std::filesystem::space("/", ec);
    if (!ec) {
        root.total_bytes = sp.capacity;
        root.free_bytes = sp.available;
    }
    drives.push_back(std::move(root));
#endif
    return drives;
}

ScanTree scan_sync(const std::string& root_path,
                   std::atomic<bool>* cancel_flag,
                   ScanProgress* progress,
                   bool use_allocated_size) {
    const auto t0 = std::chrono::steady_clock::now();
    ScanTree tree;

    // Try fast read-only NTFS MFT scan first when elevated on a local NTFS volume root.
    if (!use_allocated_size && try_scan_ntfs_mft(root_path, tree, cancel_flag, progress)) {
        const auto t1 = std::chrono::steady_clock::now();
        tree.elapsed_sec = std::chrono::duration<double>(t1 - t0).count();
        if (progress != nullptr) {
            if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
                progress->cancelled.store(true, std::memory_order_relaxed);
            }
            progress->done.store(true, std::memory_order_relaxed);
        }
        return tree;
    }

#ifdef _WIN32
    tree.method = ScanMethod::Win32Fast;
    const std::wstring root_w = normalize_root_w(root_path);
    tree.root_path = wide_to_utf8(root_w.c_str());
    if (progress != nullptr) {
        progress->set_current_path(tree.root_path);
    }

    std::string root_label = tree.root_path;
    tree.add_node(kInvalidNode, root_label, true, 0);

    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<DirWorkItem> queue;
    std::mutex tree_mutex;
    std::size_t active_workers = 0;
    bool finished = false;

    queue.push_back(DirWorkItem{0, root_w});

    const unsigned hw = std::thread::hardware_concurrency();
    const std::size_t thread_count = std::max<std::size_t>(1, std::min<std::size_t>(hw == 0 ? 4 : hw, 8));

    auto worker_fn = [&]() {
        std::vector<DirWorkItem> local_subdirs;
        std::size_t update_counter = 0;

        while (true) {
            DirWorkItem item{};
            {
                std::unique_lock<std::mutex> lock(queue_mutex);
                queue_cv.wait(lock, [&]() {
                    return finished || !queue.empty() ||
                           (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed));
                });

                if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
                    finished = true;
                    queue_cv.notify_all();
                    return;
                }
                if (queue.empty()) {
                    if (active_workers == 0) {
                        finished = true;
                        queue_cv.notify_all();
                        return;
                    }
                    continue;
                }

                item = std::move(queue.front());
                queue.pop_front();
                ++active_workers;
            }

            if (progress != nullptr && (update_counter++ % 64u) == 0) {
                progress->set_current_path(wide_to_utf8(item.path.c_str()));
            }

            DirScanResult res = scan_single_dir_win32(item.path, use_allocated_size);
            local_subdirs.clear();

            {
                std::lock_guard<std::mutex> lock(tree_mutex);
                if (res.access_denied) {
                    if (tree.valid(item.node_id)) {
                        tree.nodes[item.node_id].flags |= kFlagAccessDenied;
                    }
                    tree.error_count += 1;
                } else {
                    std::size_t subdir_idx = 0;
                    for (const ChildRecord& rec : res.entries) {
                        const std::uint32_t child_id = tree.add_node(
                            item.node_id, rec.name, rec.is_dir, rec.size, rec.flags, rec.mtime_unix);
                        if (rec.is_dir && (rec.flags & kFlagReparse) == 0 && subdir_idx < res.subdir_paths.size()) {
                            local_subdirs.push_back(DirWorkItem{child_id, std::move(res.subdir_paths[subdir_idx++])});
                        }
                    }
                }
            }

            if (progress != nullptr) {
                if (res.access_denied) {
                    progress->errors.fetch_add(1, std::memory_order_relaxed);
                } else {
                    progress->files_scanned.fetch_add(res.files, std::memory_order_relaxed);
                    progress->dirs_scanned.fetch_add(res.dirs, std::memory_order_relaxed);
                    progress->bytes_scanned.fetch_add(res.bytes, std::memory_order_relaxed);
                }
            }

            {
                std::lock_guard<std::mutex> lock(queue_mutex);
                for (auto& sub : local_subdirs) {
                    queue.push_back(std::move(sub));
                }
                --active_workers;
                if (queue.empty() && active_workers == 0) {
                    finished = true;
                    queue_cv.notify_all();
                } else if (!local_subdirs.empty()) {
                    queue_cv.notify_all();
                }
            }
        }
    };

    std::vector<std::thread> workers;
    workers.reserve(thread_count);
    for (std::size_t i = 0; i < thread_count; ++i) {
        workers.emplace_back(worker_fn);
    }
    for (auto& t : workers) {
        t.join();
    }
#else
    tree.method = ScanMethod::StdFs;
    tree.root_path = root_path;
    tree.add_node(kInvalidNode, root_path, true, 0);

    std::deque<std::pair<std::uint32_t, std::filesystem::path>> queue;
    queue.emplace_back(0, std::filesystem::path(root_path));

    while (!queue.empty()) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            break;
        }
        auto [parent_id, dir_path] = std::move(queue.front());
        queue.pop_front();

        std::error_code ec;
        std::filesystem::directory_iterator it(
            dir_path, std::filesystem::directory_options::skip_permission_denied, ec);
        if (ec) {
            tree.nodes[parent_id].flags |= kFlagAccessDenied;
            tree.error_count += 1;
            if (progress != nullptr) {
                progress->errors.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }

        for (const auto& entry : it) {
            std::error_code entry_ec;
            const auto st = entry.symlink_status(entry_ec);
            if (entry_ec) {
                continue;
            }
            const bool is_symlink = std::filesystem::is_symlink(st);
            const bool is_dir = std::filesystem::is_directory(st);
            std::uint64_t sz = 0;
            if (!is_dir && !is_symlink) {
                sz = entry.file_size(entry_ec);
                if (entry_ec) {
                    sz = 0;
                }
            }
            const std::string name = hb::path_utf8(entry.path().filename());
            const std::uint32_t cid = tree.add_node(
                parent_id, name, is_dir, sz, is_symlink ? kFlagReparse : 0);
            if (is_dir && !is_symlink) {
                queue.emplace_back(cid, entry.path());
                if (progress != nullptr) {
                    progress->dirs_scanned.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                if (progress != nullptr) {
                    progress->files_scanned.fetch_add(1, std::memory_order_relaxed);
                    progress->bytes_scanned.fetch_add(sz, std::memory_order_relaxed);
                }
            }
        }
    }
#endif

    tree.finalize_totals_and_sort();
    const auto t1 = std::chrono::steady_clock::now();
    tree.elapsed_sec = std::chrono::duration<double>(t1 - t0).count();

    if (progress != nullptr) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            progress->cancelled.store(true, std::memory_order_relaxed);
        }
        progress->done.store(true, std::memory_order_relaxed);
    }
    return tree;
}

Scanner::~Scanner() {
    cancel();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void Scanner::start(const std::string& root_path, bool use_allocated_size) {
    cancel();
    if (worker_.joinable()) {
        worker_.join();
    }

    cancel_flag_.store(false, std::memory_order_relaxed);
    progress_.reset();
    start_time_ns_.store(now_ns(), std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);

    worker_ = std::thread([this, root_path, use_allocated_size]() {
        ScanTree scanned = scan_sync(root_path, &cancel_flag_, &progress_, use_allocated_size);
        {
            std::lock_guard<std::mutex> lock(result_mutex_);
            result_ = std::make_shared<ScanTree>(std::move(scanned));
        }
        generation_.fetch_add(1, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    });
}

void Scanner::cancel() {
    cancel_flag_.store(true, std::memory_order_relaxed);
}

ScanSnapshot Scanner::snapshot_progress() const {
    ScanSnapshot snap{};
    snap.files_scanned = progress_.files_scanned.load(std::memory_order_relaxed);
    snap.dirs_scanned = progress_.dirs_scanned.load(std::memory_order_relaxed);
    snap.bytes_scanned = progress_.bytes_scanned.load(std::memory_order_relaxed);
    snap.errors = progress_.errors.load(std::memory_order_relaxed);
    snap.running = running_.load(std::memory_order_acquire);
    snap.done = progress_.done.load(std::memory_order_relaxed);
    snap.cancelled = progress_.cancelled.load(std::memory_order_relaxed);
    if (snap.running) {
        const std::int64_t t0 = start_time_ns_.load(std::memory_order_relaxed);
        snap.elapsed_sec = static_cast<double>(now_ns() - t0) / 1e9;
    } else if (auto r = result()) {
        snap.elapsed_sec = r->elapsed_sec;
    }
    {
        std::lock_guard<std::mutex> lock(progress_.path_mutex);
        snap.current_path = progress_.current_path;
    }
    return snap;
}

std::shared_ptr<const ScanTree> Scanner::result() const {
    std::lock_guard<std::mutex> lock(result_mutex_);
    return result_;
}

std::shared_ptr<ScanTree> Scanner::result_mutable() const {
    std::lock_guard<std::mutex> lock(result_mutex_);
    return result_;
}

} // namespace hb::disk
