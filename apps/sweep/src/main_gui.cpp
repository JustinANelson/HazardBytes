#include "hb/disk/analysis.hpp"
#include "hb/files.hpp"
#include "hb/disk/cleanup.hpp"
#include "hb/disk/scanner.hpp"
#include "hb/disk/startup.hpp"
#include "hb/disk/treemap.hpp"
#include "hb/disk/triage.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
#include "hb/ui/platform.hpp"
#include "hb/ui/dialogs.hpp"
#include "hb/ui/screenshot.hpp"
#include "hb/ui/theme.hpp"
#include "hb/ui/window.hpp"
#include "hb/version.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::filesystem::path fs_path_from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

struct PendingPathPick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_path_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* state = static_cast<PendingPathPick*>(userdata);
    if (state == nullptr || filelist == nullptr || filelist[0] == nullptr || filelist[0][0] == '\0') {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->path = filelist[0];
        state->has_value = true;
    }
    SDL_Event ev{};
    ev.type = state->wake_event;
    SDL_PushEvent(&ev);
}

bool contains_icase(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    if (needle.size() > haystack.size()) {
        return false;
    }
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

const char* category_name(std::uint8_t category) {
    using hb::disk::FileCategory;
    switch (static_cast<FileCategory>(category)) {
        case FileCategory::Folder: return "Folder";
        case FileCategory::Video: return "Video";
        case FileCategory::Image: return "Image";
        case FileCategory::Audio: return "Audio";
        case FileCategory::Archive: return "Archive";
        case FileCategory::Document: return "Doc";
        case FileCategory::Code: return "Code";
        case FileCategory::Executable: return "Binary";
        case FileCategory::Other:
        default: return "Other";
    }
}

const char* scan_method_name(hb::disk::ScanMethod m) {
    switch (m) {
        case hb::disk::ScanMethod::NtfsMft: return "NTFS MFT";
        case hb::disk::ScanMethod::Win32Fast: return "Win32 Fast";
        case hb::disk::ScanMethod::StdFs: return "StdFS";
    }
    return "Unknown";
}

ImU32 category_color(std::uint8_t category, bool dark, bool hovered) {
    using hb::disk::FileCategory;
    int r = 100, g = 116, b = 139;
    switch (static_cast<FileCategory>(category)) {
        case FileCategory::Folder:     r = 59;  g = 130; b = 246; break;
        case FileCategory::Video:      r = 225; g = 82;  b = 88;  break;
        case FileCategory::Image:      r = 139; g = 92;  b = 246; break;
        case FileCategory::Audio:      r = 236; g = 72;  b = 153; break;
        case FileCategory::Archive:    r = 217; g = 149; b = 36;  break;
        case FileCategory::Document:   r = 20;  g = 160; b = 133; break;
        case FileCategory::Code:       r = 16;  g = 185; b = 129; break;
        case FileCategory::Executable: r = 234; g = 112; b = 52;  break;
        case FileCategory::Other:
        default:                       r = 90;  g = 106; b = 126; break;
    }
    if (!dark) {
        r = std::min(255, r + 18);
        g = std::min(255, g + 18);
        b = std::min(255, b + 18);
    }
    if (hovered) {
        r = std::min(255, r + 32);
        g = std::min(255, g + 32);
        b = std::min(255, b + 32);
    }
    return IM_COL32(r, g, b, 255);
}

std::string format_count(std::uint64_t n) {
    std::string s = std::to_string(n);
    std::string out;
    out.reserve(s.size() + s.size() / 3);
    const std::size_t len = s.size();
    for (std::size_t i = 0; i < len; ++i) {
        if (i > 0 && (len - i) % 3 == 0) {
            out.push_back(',');
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string format_pct(std::uint64_t part, std::uint64_t total) {
    char buf[32];
    const double pct = total > 0 ? (100.0 * static_cast<double>(part) / static_cast<double>(total)) : 0.0;
    std::snprintf(buf, sizeof(buf), "%.1f%%", pct);
    return std::string(buf);
}

std::string format_drive_label(const hb::disk::DriveInfo& d) {
    std::ostringstream oss;
    oss << d.root;
    if (!d.label.empty()) {
        oss << " (" << d.label << ")";
    }
    oss << " [" << hb::format_bytes(d.free_bytes) << " free / " << hb::format_bytes(d.total_bytes) << "]";
    return oss.str();
}

enum class SortColumn {
    Name = 0,
    Size = 2,
    Items = 3,
    Pct = 4,
};

enum class ActiveTab {
    Explorer = 0,
    TopFiles = 1,
    FileTypes = 2,
    Duplicates = 3,
    Cleanup = 4,
    Startup = 5,
    Installed = 6,
};

struct StartupState {
    std::vector<hb::disk::StartupEntry> entries;
    std::atomic<bool> running{false};
    std::atomic<bool> cancel_flag{false};
    std::mutex result_mutex;
    bool has_result = false;
    std::vector<hb::disk::StartupEntry> pending_entries;
    bool scanned = false;
    bool only_flagged = false;
    bool hide_microsoft_signed = false;
    bool include_ms_tasks = false;
    int context_index = -1;
    bool open_context_popup = false;
    std::thread worker;

    ~StartupState() {
        cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    }

    void start_scan(bool include_ms) {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        include_ms_tasks = include_ms;
        cancel_flag.store(false, std::memory_order_relaxed);
        running.store(true, std::memory_order_release);

        worker = std::thread([this, include_ms]() {
            auto list = hb::disk::enumerate_startup_entries(include_ms);
            hb::disk::verify_startup_signatures(list, &cancel_flag);
            {
                std::lock_guard<std::mutex> lock(result_mutex);
                pending_entries = std::move(list);
                has_result = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

struct CleanupState {
    std::vector<hb::disk::CleanupTarget> targets;
    std::vector<bool> selected;
    std::atomic<bool> running{false};
    std::atomic<bool> cancel_flag{false};
    std::mutex result_mutex;
    bool has_analysis_result = false;
    bool has_clean_report = false;
    std::vector<hb::disk::CleanupTarget> pending_targets;
    hb::disk::CleanupReport pending_report{};
    bool analyzed = false;
    std::thread worker;

    ~CleanupState() {
        cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    }

    void start_analyze() {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        cancel_flag.store(false, std::memory_order_relaxed);
        running.store(true, std::memory_order_release);

        worker = std::thread([this]() {
            auto list = hb::disk::discover_cleanup_targets();
            hb::disk::analyze_cleanup_targets(list, &cancel_flag);
            {
                std::lock_guard<std::mutex> lock(result_mutex);
                pending_targets = std::move(list);
                has_analysis_result = true;
            }
            running.store(false, std::memory_order_release);
        });
    }

    void start_clean() {
        if (running.load()) return;
        std::vector<hb::disk::CleanupTarget> chosen;
        for (std::size_t i = 0; i < targets.size() && i < selected.size(); ++i) {
            if (selected[i] && targets[i].total_bytes > 0) {
                chosen.push_back(targets[i]);
            }
        }
        if (chosen.empty()) return;

        if (worker.joinable()) worker.join();
        cancel_flag.store(false, std::memory_order_relaxed);
        running.store(true, std::memory_order_release);

        worker = std::thread([this, chosen = std::move(chosen)]() {
            hb::disk::CleanupReport total{};
            for (const auto& t : chosen) {
                if (cancel_flag.load(std::memory_order_relaxed)) break;
                const auto r = hb::disk::clean_target(t, &cancel_flag);
                total.bytes_freed += r.bytes_freed;
                total.files_removed += r.files_removed;
                total.files_skipped += r.files_skipped;
            }
            auto updated = hb::disk::discover_cleanup_targets();
            hb::disk::analyze_cleanup_targets(updated, &cancel_flag);
            {
                std::lock_guard<std::mutex> lock(result_mutex);
                pending_report = total;
                has_clean_report = true;
                pending_targets = std::move(updated);
                has_analysis_result = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

struct TriageState {
    bool open_popup = false;
    std::string path;
    std::string name;
    std::uint64_t size = 0;
    std::uint32_t mtime_unix = 0;
    bool is_protected = false;

    std::atomic<bool> running{false};
    std::atomic<bool> cancel_flag{false};
    std::mutex mutex;
    bool done = false;
    std::string sha256;
    hb::disk::SignatureInfo sig{};
    std::thread worker;

    ~TriageState() {
        cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    }

    void start(std::string file_path, std::string file_name, std::uint64_t file_size, std::uint32_t mtime) {
        cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();

        path = std::move(file_path);
        name = std::move(file_name);
        size = file_size;
        mtime_unix = mtime;
        is_protected = hb::disk::is_protected_system_path(path);
        open_popup = true;

        {
            std::lock_guard<std::mutex> lock(mutex);
            done = false;
            sha256.clear();
            sig = {};
        }

        cancel_flag.store(false, std::memory_order_relaxed);
        running.store(true, std::memory_order_release);

        const std::string target = path;
        worker = std::thread([this, target]() {
            const auto p = fs_path_from_utf8(target);
            const auto sig_res = hb::disk::verify_authenticode_offline(p);
            const auto sha_res = hb::disk::sha256_file_hex(p, &cancel_flag);
            {
                std::lock_guard<std::mutex> lock(mutex);
                sig = sig_res;
                sha256 = sha_res;
                done = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

struct AppState {
    bool portable = false;
    bool elevated = false;
    bool dark_theme = true;
    std::filesystem::path config_dir;

    std::vector<hb::disk::DriveInfo> drives;
    int selected_drive = 0;
    std::string target_path;

    hb::disk::Scanner scanner;
    std::shared_ptr<hb::disk::ScanTree> tree;
    std::uint64_t seen_generation = 0;
    std::uint64_t tree_revision = 0;

    std::uint32_t current_root_id = 0;
    std::uint32_t selected_node_id = hb::disk::kInvalidNode;
    std::uint32_t hovered_tile_node = hb::disk::kInvalidNode;
    std::uint32_t context_node_id = hb::disk::kInvalidNode;

    ActiveTab active_tab = ActiveTab::Explorer;
    char filter_buf[128]{};
    std::string cached_filter;
    std::uint32_t cached_rows_root = hb::disk::kInvalidNode;
    std::uint64_t cached_rows_rev = 0;
    SortColumn sort_col = SortColumn::Size;
    bool sort_desc = true;
    std::vector<std::uint32_t> visible_rows;

    std::vector<hb::disk::TreemapTile> cached_tiles;
    std::uint32_t cached_map_root = hb::disk::kInvalidNode;
    std::uint64_t cached_map_rev = 0;
    float cached_map_w = 0.0f;
    float cached_map_h = 0.0f;

    // Analysis caches
    std::uint32_t cached_analysis_root = hb::disk::kInvalidNode;
    std::uint64_t cached_analysis_rev = 0;
    int cached_age_filter_idx = -1;
    int age_filter_idx = 0; // 0: All, 1: >90d, 2: >180d, 3: >1y
    std::vector<hb::disk::FileEntry> top_files;
    std::vector<hb::disk::ExtensionStat> ext_stats;

    // Duplicate finder
    hb::disk::DuplicateScanner dup_scanner;
    std::uint64_t seen_dup_gen = 0;
    std::vector<hb::disk::DuplicateGroup> dup_groups;
    std::set<std::uint32_t> dup_selected_ids;
    bool open_dup_batch_recycle = false;
    int dup_min_size_idx = 1;
    bool use_allocated_size = false;
    bool open_shortcuts = false;

    // Cleanup, Startup, Installed & Triage
    CleanupState cleanup;
    std::vector<hb::disk::ArtifactHit> artifact_hits;
    std::atomic<bool> artifact_running{false};
    std::atomic<bool> artifact_cancel{false};
    std::mutex artifact_mutex;
    bool artifact_has_result = false;
    bool artifact_scanned = false;
    std::vector<hb::disk::ArtifactHit> pending_artifacts;
    std::thread artifact_worker;
    char exclusions_buf[512] = "Windows\\WinSxS;node_modules\\.cache";
    bool open_exclusions_modal = false;
    bool open_cleanup_confirm = false;
    bool open_cleanup_preview = false;
    std::string cleanup_preview_title;
    std::vector<hb::disk::CleanupFilePreview> cleanup_preview_rows;

    bool is_excluded_path(std::string_view p) const {
        std::string low_p(p);
        for (char& c : low_p) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::string_view raw(exclusions_buf);
        std::size_t pos = 0;
        while (pos < raw.size()) {
            const std::size_t semi = raw.find(';', pos);
            std::string_view tok = (semi == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, semi - pos);
            while (!tok.empty() && tok.front() == ' ') tok.remove_prefix(1);
            while (!tok.empty() && tok.back() == ' ') tok.remove_suffix(1);
            if (!tok.empty()) {
                std::string low_t(tok);
                for (char& c : low_t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (low_p.find(low_t) != std::string::npos) return true;
            }
            if (semi == std::string_view::npos) break;
            pos = semi + 1;
        }
        return false;
    }

    void start_artifact_scan(const std::string& root) {
        if (artifact_running.load()) return;
        if (artifact_worker.joinable()) artifact_worker.join();
        artifact_cancel.store(false, std::memory_order_relaxed);
        artifact_running.store(true, std::memory_order_release);
        artifact_worker = std::thread([this, root]() {
            auto hits = hb::disk::find_empty_and_dev_artifacts(fs_path_from_utf8(root), 200, &artifact_cancel);
            {
                std::lock_guard<std::mutex> lock(artifact_mutex);
                pending_artifacts = std::move(hits);
                artifact_has_result = true;
            }
            artifact_running.store(false, std::memory_order_release);
        });
    }
    StartupState startup;
    std::vector<hb::disk::StartupDiffItem> startup_diff_rows;
    bool open_startup_diff_modal = false;
    TriageState triage;
    bool installed_loaded = false;
    std::vector<hb::disk::InstalledApp> installed_apps;
    std::vector<hb::disk::FolderGrowth> snap_diff_rows;
    bool open_snap_diff_modal = false;
    int force_tab = -1;
    PendingPathPick save_snap_pick;
    PendingPathPick diff_snap_pick;
    PendingPathPick save_startup_base_pick;
    PendingPathPick diff_startup_base_pick;
    PendingPathPick save_startup_csv_pick;

    // Delete safety modal
    bool open_delete_modal = false;
    std::uint32_t delete_node_id = hb::disk::kInvalidNode;
    std::string delete_path;
    bool delete_is_protected = false;
    std::string toast_message;
    double toast_expire_time = 0.0;

    float split_ratio = 0.48f;
    bool open_context_popup = false;
    PendingPathPick folder_pick;
    PendingPathPick save_csv_pick;
    ActiveTab pending_export_tab = ActiveTab::Explorer;

    void show_toast(std::string msg, double seconds = 5.0) {
        toast_message = std::move(msg);
        toast_expire_time = ImGui::GetTime() + seconds;
    }

    std::uint64_t age_filter_seconds() const {
        constexpr std::uint64_t kDay = 86400ULL;
        switch (age_filter_idx) {
            case 1: return 90ULL * kDay;
            case 2: return 180ULL * kDay;
            case 3: return 365ULL * kDay;
            default: return 0;
        }
    }

    std::uint64_t dup_min_bytes() const {
        static constexpr std::uint64_t kSizes[] = {
            100ULL * 1024ULL,
            1024ULL * 1024ULL,
            10ULL * 1024ULL * 1024ULL,
            100ULL * 1024ULL * 1024ULL,
        };
        return kSizes[std::clamp(dup_min_size_idx, 0, 3)];
    }

    void start_scan(const std::string& path) {
        if (path.empty()) return;
        dup_scanner.clear();
        dup_groups.clear();
        dup_selected_ids.clear();
        target_path = path;
        selected_node_id = hb::disk::kInvalidNode;
        hovered_tile_node = hb::disk::kInvalidNode;
        scanner.start(path, use_allocated_size);
    }

    void invalidate_views() {
        ++tree_revision;
        cached_rows_rev = 0;
        cached_map_rev = 0;
        cached_analysis_rev = 0;
    }

    void refresh_rows_if_needed() {
        if (!tree || !tree->valid(current_root_id)) {
            visible_rows.clear();
            return;
        }
        const std::string filter_str(filter_buf);
        if (cached_rows_rev == tree_revision &&
            cached_rows_root == current_root_id &&
            cached_filter == filter_str) {
            return;
        }
        cached_rows_rev = tree_revision;
        cached_rows_root = current_root_id;
        cached_filter = filter_str;

        visible_rows.clear();
        for (std::uint32_t cid : tree->children_of(current_root_id)) {
            if (contains_icase(tree->name_of(cid), filter_str)) {
                visible_rows.push_back(cid);
            }
        }
        sort_visible_rows();
    }

    void refresh_analysis_if_needed() {
        if (!tree || !tree->valid(current_root_id)) {
            top_files.clear();
            ext_stats.clear();
            return;
        }
        if (cached_analysis_rev == tree_revision &&
            cached_analysis_root == current_root_id &&
            cached_age_filter_idx == age_filter_idx) {
            return;
        }
        const bool need_exts = (cached_analysis_rev != tree_revision || cached_analysis_root != current_root_id);
        cached_analysis_rev = tree_revision;
        cached_analysis_root = current_root_id;
        cached_age_filter_idx = age_filter_idx;
        top_files = hb::disk::compute_top_files(*tree, current_root_id, 500, age_filter_seconds());
        if (need_exts) {
            ext_stats = hb::disk::compute_extension_stats(*tree, current_root_id);
        }
    }

    void sort_visible_rows() {
        if (!tree) return;
        std::sort(visible_rows.begin(), visible_rows.end(), [&](std::uint32_t a, std::uint32_t b) {
            const auto& na = tree->nodes[a];
            const auto& nb = tree->nodes[b];
            int cmp = 0;
            switch (sort_col) {
                case SortColumn::Name:
                    cmp = tree->name_of(a).compare(tree->name_of(b));
                    break;
                case SortColumn::Items: {
                    const std::uint64_t ia = static_cast<std::uint64_t>(na.file_count) + na.dir_count;
                    const std::uint64_t ib = static_cast<std::uint64_t>(nb.file_count) + nb.dir_count;
                    cmp = (ia < ib) ? -1 : (ia > ib ? 1 : 0);
                    break;
                }
                case SortColumn::Size:
                case SortColumn::Pct:
                default:
                    cmp = (na.size < nb.size) ? -1 : (na.size > nb.size ? 1 : 0);
                    break;
            }
            if (cmp == 0) return a < b;
            return sort_desc ? (cmp > 0) : (cmp < 0);
        });
    }

    void drill_to(std::uint32_t node_id) {
        if (!tree || !tree->valid(node_id) || !tree->nodes[node_id].is_dir()) return;
        current_root_id = node_id;
        selected_node_id = node_id;
        cached_rows_root = hb::disk::kInvalidNode;
        cached_map_root = hb::disk::kInvalidNode;
        cached_analysis_root = hb::disk::kInvalidNode;
    }

    void go_up() {
        if (!tree || !tree->valid(current_root_id) || current_root_id == 0) return;
        const std::uint32_t parent = tree->nodes[current_root_id].parent;
        if (tree->valid(parent)) drill_to(parent);
    }

    void request_delete(std::uint32_t node_id) {
        if (!tree || !tree->valid(node_id) || tree->nodes[node_id].is_deleted()) return;
        delete_node_id = node_id;
        delete_path = tree->full_path(node_id);
        delete_is_protected = hb::disk::is_protected_system_path(delete_path);
        open_delete_modal = true;
    }

    void request_triage(std::uint32_t node_id) {
        if (!tree || !tree->valid(node_id) || tree->nodes[node_id].is_dir()) return;
        const auto& n = tree->nodes[node_id];
        triage.start(tree->full_path(node_id), std::string(tree->name_of(node_id)), n.size, n.mtime_unix);
    }

    void remove_deleted_from_dups(std::uint32_t node_id) {
        for (auto it = dup_groups.begin(); it != dup_groups.end();) {
            auto& ids = it->node_ids;
            ids.erase(std::remove(ids.begin(), ids.end(), node_id), ids.end());
            if (ids.size() < 2) {
                it = dup_groups.erase(it);
            } else {
                ++it;
            }
        }
    }
};

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string_view(argv[i]) == "--version") {
            std::printf("%s\n", hb::kVersion);
            return 0;
        }
    }

    AppState app;
    app.portable = hb::is_portable_mode(argc, argv);
    app.elevated = hb::ui::is_running_elevated();
    app.config_dir = hb::resolve_config_dir("Sweep", app.portable);
    const auto prefs_path = app.config_dir / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    app.dark_theme = prefs.get_bool("dark_theme", true);
    {
        const std::string exc = prefs.get_string("exclusions", "Windows\\WinSxS;node_modules\\.cache");
        std::snprintf(app.exclusions_buf, sizeof(app.exclusions_buf), "%s", exc.c_str());
    }
    const int init_w = std::clamp(prefs.get_int("win_w", 1240), 960, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 760), 640, 1600);
    app.drives = hb::disk::list_drives();
    if (!app.drives.empty()) {
        app.target_path = app.drives.front().root;
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        return 1;
    }

    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    app.folder_pick.wake_event = wake_evt;
    app.save_csv_pick.wake_event = wake_evt;
    app.save_snap_pick.wake_event = wake_evt;
    app.diff_snap_pick.wake_event = wake_evt;
    app.save_startup_base_pick.wake_event = wake_evt;
    app.diff_startup_base_pick.wake_event = wake_evt;
    app.save_startup_csv_pick.wake_event = wake_evt;

    std::string screenshot_path;
    std::string scan_arg;
    std::string tab_arg;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) continue;
        const std::string_view arg(argv[i]);
        if (arg == "--portable") continue;
        if (arg == "--screenshot" && i + 1 < argc) { screenshot_path = argv[++i]; continue; }
        if (arg == "--tab" && i + 1 < argc) { tab_arg = argv[++i]; continue; }
        if (!arg.empty() && arg[0] != '-') scan_arg = std::string(arg);
    }
    if (tab_arg == "installed") app.force_tab = 6;
    else if (tab_arg == "startup") app.force_tab = 5;
    else if (tab_arg == "cleanup") app.force_tab = 4;

    std::string window_title = std::string("HazardBytes Sweep v") + hb::kVersion;
    if (app.portable) window_title += " [Portable]";
    if (app.elevated) window_title += " [Admin]";

    SDL_Window* window = SDL_CreateWindow(
        window_title.c_str(),
        init_w,
        init_h,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window == nullptr) {
        SDL_Quit();
        return 1;
    }
    SDL_SetWindowMinimumSize(window, 960, 640);
    if (screenshot_path.empty()) hb::ui::restore_window(window, prefs);

    SDL_Renderer* renderer = SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software");
    if (renderer == nullptr) renderer = SDL_CreateRenderer(window, nullptr);
    if (renderer == nullptr) {
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(app.dark_theme, hb::ui::kAccentSweep);

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    if (!scan_arg.empty()) app.start_scan(scan_arg);

    bool running = true;
    bool needs_redraw = true;
    bool was_busy = false;
    int idle_frames_after_event = screenshot_path.empty() ? 2 : 10;
    int frame_counter = 0;

    while (running) {
        const bool scanning = app.scanner.is_running();
        const bool dup_scanning = app.dup_scanner.is_running();
        const bool cleanup_busy = app.cleanup.running.load(std::memory_order_acquire);
        const bool startup_busy = app.startup.running.load(std::memory_order_acquire);
        const bool triage_busy = app.triage.running.load(std::memory_order_acquire);
        const bool busy = scanning || dup_scanning || cleanup_busy || startup_busy || triage_busy;
        const bool has_toast = !app.toast_message.empty() && ImGui::GetTime() < app.toast_expire_time;
        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : ((busy || idle_frames_after_event > 0 || has_toast)
                                       ? SDL_WaitEventTimeout(&ev, (busy || idle_frames_after_event > 0) ? 16 : 250)
                                       : SDL_WaitEvent(&ev));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT) {
                    running = false;
                } else if (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                           ev.window.windowID == SDL_GetWindowID(window)) {
                    running = false;
                } else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                }
                needs_redraw = true;
                idle_frames_after_event = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        // Folder picker result
        {
            std::string picked;
            {
                std::lock_guard<std::mutex> lock(app.folder_pick.mutex);
                if (app.folder_pick.has_value) {
                    picked = std::move(app.folder_pick.path);
                    app.folder_pick.has_value = false;
                }
            }
            if (!picked.empty()) {
                app.start_scan(picked);
                needs_redraw = true;
                idle_frames_after_event = 3;
            }
        }

        // Save CSV dialog result
        {
            std::string save_path;
            {
                std::lock_guard<std::mutex> lock(app.save_csv_pick.mutex);
                if (app.save_csv_pick.has_value) {
                    save_path = std::move(app.save_csv_pick.path);
                    app.save_csv_pick.has_value = false;
                }
            }
            if (!save_path.empty() && app.tree && app.tree->valid(app.current_root_id)) {
                const auto out_p = fs_path_from_utf8(save_path);
                bool ok = false;
                if (app.pending_export_tab == ActiveTab::TopFiles) {
                    app.refresh_analysis_if_needed();
                    ok = hb::disk::export_top_files_csv(*app.tree, app.top_files, out_p);
                } else if (app.pending_export_tab == ActiveTab::FileTypes) {
                    app.refresh_analysis_if_needed();
                    ok = hb::disk::export_extensions_csv(app.ext_stats, app.tree->nodes[app.current_root_id].size, out_p);
                } else {
                    ok = hb::disk::export_folder_csv(*app.tree, app.current_root_id, out_p);
                }
                app.show_toast(ok ? ("Exported CSV: " + save_path) : "CSV export failed.");
                needs_redraw = true;
                idle_frames_after_event = 3;
            }
        }

        // Snapshot save/diff dialog results
        {
            std::string snap_p;
            {
                std::lock_guard<std::mutex> lock(app.save_snap_pick.mutex);
                if (app.save_snap_pick.has_value) { snap_p = std::move(app.save_snap_pick.path); app.save_snap_pick.has_value = false; }
            }
            if (!snap_p.empty() && app.tree && !app.tree->nodes.empty()) {
                app.show_toast(hb::disk::save_dir_snapshot(*app.tree, fs_path_from_utf8(snap_p))
                                   ? ("Saved snapshot: " + snap_p)
                                   : "Failed to save snapshot.");
                needs_redraw = true;
            }
            std::string diff_p;
            {
                std::lock_guard<std::mutex> lock(app.diff_snap_pick.mutex);
                if (app.diff_snap_pick.has_value) { diff_p = std::move(app.diff_snap_pick.path); app.diff_snap_pick.has_value = false; }
            }
            if (!diff_p.empty() && app.tree && !app.tree->nodes.empty()) {
                app.snap_diff_rows = hb::disk::diff_with_snapshot(*app.tree, fs_path_from_utf8(diff_p), 100);
                app.open_snap_diff_modal = true;
                needs_redraw = true;
            }
            auto take_one = [](PendingPathPick& p) -> std::string {
                std::lock_guard<std::mutex> lock(p.mutex);
                if (!p.has_value) return {};
                p.has_value = false;
                return std::move(p.path);
            };
            if (std::string sbp = take_one(app.save_startup_base_pick); !sbp.empty()) {
                app.show_toast(hb::disk::save_startup_baseline(app.startup.entries, fs_path_from_utf8(sbp))
                                   ? ("Saved startup baseline: " + sbp)
                                   : "Failed to save startup baseline.");
                needs_redraw = true;
            }
            if (std::string dbp = take_one(app.diff_startup_base_pick); !dbp.empty()) {
                app.startup_diff_rows = hb::disk::diff_startup_baseline(app.startup.entries, fs_path_from_utf8(dbp));
                app.open_startup_diff_modal = true;
                needs_redraw = true;
            }
            if (std::string scp = take_one(app.save_startup_csv_pick); !scp.empty()) {
                app.show_toast(hb::disk::export_startup_csv(app.startup.entries, fs_path_from_utf8(scp))
                                   ? ("Exported startup CSV: " + scp)
                                   : "Startup CSV export failed.");
                needs_redraw = true;
            }
        }

        // Cleanup background results
        {
            std::lock_guard<std::mutex> lock(app.cleanup.result_mutex);
            if (app.cleanup.has_analysis_result) {
                const bool preserve_sel = app.cleanup.targets.size() == app.cleanup.pending_targets.size();
                std::vector<bool> old_sel = app.cleanup.selected;
                app.cleanup.targets = std::move(app.cleanup.pending_targets);
                app.cleanup.selected.resize(app.cleanup.targets.size(), false);
                for (std::size_t i = 0; i < app.cleanup.targets.size(); ++i) {
                    app.cleanup.selected[i] = preserve_sel ? old_sel[i] : app.cleanup.targets[i].default_selected;
                }
                app.cleanup.has_analysis_result = false;
                app.cleanup.analyzed = true;
                needs_redraw = true;
                idle_frames_after_event = 3;
            }
            if (app.cleanup.has_clean_report) {
                const auto r = app.cleanup.pending_report;
                app.cleanup.has_clean_report = false;
                char msg[192];
                std::snprintf(msg, sizeof(msg), "Cleanup complete: freed %s (%s removed, %s in-use skipped).",
                              hb::format_bytes(r.bytes_freed).c_str(),
                              format_count(r.files_removed).c_str(),
                              format_count(r.files_skipped).c_str());
                app.show_toast(msg, 6.0);
                needs_redraw = true;
                idle_frames_after_event = 3;
            }
        }

        // Startup background results
        {
            std::lock_guard<std::mutex> lock(app.artifact_mutex);
            if (app.artifact_has_result) {
                app.artifact_hits.clear();
                for (auto& h : app.pending_artifacts) {
                    if (!app.is_excluded_path(hb::path_utf8(h.path))) app.artifact_hits.push_back(std::move(h));
                }
                app.pending_artifacts.clear();
                app.artifact_has_result = false;
                app.artifact_scanned = true;
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(app.startup.result_mutex);
            if (app.startup.has_result) {
                app.startup.entries = std::move(app.startup.pending_entries);
                app.startup.has_result = false;
                app.startup.scanned = true;
                needs_redraw = true;
                idle_frames_after_event = 3;
            }
        }

        // Completed disk scan
        const std::uint64_t gen = app.scanner.generation();
        if (gen != app.seen_generation) {
            app.seen_generation = gen;
            app.tree = app.scanner.result_mutable();
            app.current_root_id = 0;
            app.selected_node_id = app.tree && !app.tree->nodes.empty() ? 0 : hb::disk::kInvalidNode;
            app.invalidate_views();
            needs_redraw = true;
            idle_frames_after_event = 3;
        }

        // Completed duplicate scan
        const std::uint64_t dgen = app.dup_scanner.generation();
        if (dgen != app.seen_dup_gen) {
            app.seen_dup_gen = dgen;
            app.dup_groups = app.dup_scanner.result();
            needs_redraw = true;
            idle_frames_after_event = 3;
        }

        if (busy || was_busy) needs_redraw = true;
        was_busy = busy;

        if (!needs_redraw && idle_frames_after_event <= 0) continue;
        needs_redraw = false;
        if (idle_frames_after_event > 0) --idle_frames_after_event;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        constexpr ImGuiWindowFlags kRootFlags =
            ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse;

        ImGui::Begin("HazardBytesDiskRoot", nullptr, kRootFlags);

        // --- Brand Header ---
        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Disk Analyzer, Cleanup & Startup Auditor";
            hb::ui::draw_brand_header("Sweep", sub.c_str(), hb::ui::kAccentSweep, app.portable, app.dark_theme);
        }

        // --- Top Toolbar ---
        {
            ImGui::SetNextItemWidth(250.0f);
            const std::string preview =
                (!app.drives.empty() && app.selected_drive >= 0 &&
                 app.selected_drive < static_cast<int>(app.drives.size()))
                    ? format_drive_label(app.drives[app.selected_drive])
                    : app.target_path;
            if (ImGui::BeginCombo("##drive", preview.c_str())) {
                for (int i = 0; i < static_cast<int>(app.drives.size()); ++i) {
                    const bool is_sel = (i == app.selected_drive);
                    const std::string lbl = format_drive_label(app.drives[i]);
                    if (ImGui::Selectable(lbl.c_str(), is_sel)) {
                        app.selected_drive = i;
                        app.target_path = app.drives[i].root;
                    }
                    if (is_sel) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }

            hb::ui::same_line_wrap(76.0f, 6.0f);
            if (ImGui::Button("Folder...")) {
                SDL_ShowOpenFolderDialog(on_path_picked, &app.folder_pick, window,
                                         app.target_path.empty() ? nullptr : app.target_path.c_str(), false);
            }

            hb::ui::same_line_wrap(64.0f, 6.0f);
            if (scanning) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.22f, 0.24f, 1.0f));
                if (ImGui::Button("Cancel")) app.scanner.cancel();
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kAccentSweep);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.98f, 0.56f, 0.24f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.09f, 0.11f, 1.0f));
                if (ImGui::Button("Scan")) app.start_scan(app.target_path);
                ImGui::PopStyleColor(3);
            }

            hb::ui::same_line_wrap(170.0f, 6.0f);
            ImGui::SetNextItemWidth(170.0f);
            ImGui::InputTextWithHint("##filter", "Filter...", app.filter_buf, sizeof(app.filter_buf));

            hb::ui::same_line_wrap(88.0f, 6.0f);
            ImGui::BeginDisabled(!app.tree || app.tree->nodes.empty());
            if (ImGui::Button("Export CSV")) {
                app.pending_export_tab = app.active_tab;
                static constexpr SDL_DialogFileFilter kCsvFilters[] = {{"CSV files", "csv"}, {"All files", "*"}};
                hb::ui::show_save_dialog(on_path_picked, &app.save_csv_pick, window,
                                       kCsvFilters, 2, "hazardbytes_sweep_export.csv");
            }
            hb::ui::same_line_wrap(84.0f, 6.0f);
            if (ImGui::Button("Save Snap")) {
                static constexpr SDL_DialogFileFilter kSnapFilters[] = {{"Snapshot TSV", "hbsnap"}, {"All files", "*"}};
                hb::ui::show_save_dialog(on_path_picked, &app.save_snap_pick, window,
                                       kSnapFilters, 2, "drive_snapshot.hbsnap");
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Save folder sizes now to compare later ('What Ate My Disk?')");
            hb::ui::same_line_wrap(80.0f, 6.0f);
            if (ImGui::Button("Diff Snap")) {
                static constexpr SDL_DialogFileFilter kSnapFilters[] = {{"Snapshot TSV", "hbsnap"}, {"All files", "*"}};
                SDL_ShowOpenFileDialog(on_path_picked, &app.diff_snap_pick, window,
                                       kSnapFilters, 2, nullptr, false);
            }
            ImGui::EndDisabled();

            hb::ui::same_line_wrap(92.0f, 6.0f);
            ImGui::Checkbox("Alloc Size", &app.use_allocated_size);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Use NTFS allocated/compressed size (GetCompressedFileSizeW) on next scan");
            }

#ifdef _WIN32
            if (!app.elevated) {
                hb::ui::same_line_wrap(100.0f, 8.0f);
                if (hb::ui::compact_button("Admin (MFT)")) {
                    std::string relaunch_args;
                    if (app.portable) relaunch_args += "--portable ";
                    if (!app.target_path.empty()) relaunch_args += "\"" + app.target_path + "\"";
                    if (hb::ui::relaunch_elevated(relaunch_args)) running = false;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Relaunch elevated for fast read-only NTFS MFT scanning");
                }
            }
#endif
        }

        // --- Breadcrumb Bar ---
        {
            const bool can_up = app.tree && app.tree->valid(app.current_root_id) && app.current_root_id != 0;
            ImGui::BeginDisabled(!can_up);
            if (ImGui::Button("Up")) app.go_up();
            ImGui::EndDisabled();

            ImGui::SameLine();
            if (app.tree && app.tree->valid(app.current_root_id)) {
                std::vector<std::uint32_t> crumbs;
                std::uint32_t cur = app.current_root_id;
                while (app.tree->valid(cur)) {
                    crumbs.push_back(cur);
                    if (cur == 0) break;
                    cur = app.tree->nodes[cur].parent;
                }
                std::reverse(crumbs.begin(), crumbs.end());

                for (std::size_t i = 0; i < crumbs.size(); ++i) {
                    const std::uint32_t id = crumbs[i];
                    std::string label(app.tree->name_of(id));
                    if (label.empty()) label = app.tree->root_path;
                    if (i > 0) {
                        ImGui::SameLine(0.0f, 3.0f);
                        ImGui::TextDisabled(">");
                        ImGui::SameLine(0.0f, 3.0f);
                    }
                    ImGui::PushID(static_cast<int>(id));
                    if (hb::ui::compact_button(label.c_str())) app.drill_to(id);
                    ImGui::PopID();
                }
            } else if (!app.target_path.empty()) {
                ImGui::TextDisabled("Target: %s (click Scan, Folder..., or open Cleanup tab)", app.target_path.c_str());
            }
        }

        const float status_bar_h = ImGui::GetFrameHeight() + 10.0f;

        if (ImGui::BeginTabBar("MainTabs")) {
            // ==================== TAB 1: EXPLORER ====================
            if (ImGui::BeginTabItem("Explorer")) {
                app.active_tab = ActiveTab::Explorer;
                const float splitter_h = 6.0f;
                const float legend_h = 20.0f;
                const float avail_h = std::max(160.0f, ImGui::GetContentRegionAvail().y - status_bar_h - splitter_h - legend_h);
                const float table_h = std::clamp(avail_h * app.split_ratio, 80.0f, avail_h - 80.0f);
                const float map_h = std::max(80.0f, avail_h - table_h);

                app.refresh_rows_if_needed();

                ImGui::BeginChild("TablePane", ImVec2(0.0f, table_h), true);
                if (!app.tree || app.tree->nodes.empty()) {
                    ImGui::TextDisabled(scanning ? "Scanning drive..." : "No scan results yet. Select a drive or folder and click Scan.");
                } else {
                    const std::uint64_t parent_size = app.tree->nodes[app.current_root_id].size;
                    constexpr ImGuiTableFlags kTableFlags =
                        ImGuiTableFlags_Sortable |
                        ImGuiTableFlags_Resizable |
                        ImGuiTableFlags_RowBg |
                        ImGuiTableFlags_BordersInnerV |
                        ImGuiTableFlags_ScrollY |
                        ImGuiTableFlags_SizingStretchProp;

                    if (ImGui::BeginTable("DiskTable", 5, kTableFlags)) {
                        ImGui::TableSetupScrollFreeze(0, 1);
                        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 3.2f);
                        ImGui::TableSetupColumn("Usage", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoSort, 150.0f);
                        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending, 95.0f);
                        ImGui::TableSetupColumn("Items", ImGuiTableColumnFlags_WidthFixed, 90.0f);
                        ImGui::TableSetupColumn("%", ImGuiTableColumnFlags_WidthFixed, 60.0f);
                        ImGui::TableHeadersRow();

                        if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
                            if (specs->SpecsDirty && specs->SpecsCount > 0) {
                                const auto& s = specs->Specs[0];
                                app.sort_col = static_cast<SortColumn>(s.ColumnIndex);
                                app.sort_desc = (s.SortDirection == ImGuiSortDirection_Descending);
                                app.sort_visible_rows();
                                specs->SpecsDirty = false;
                            }
                        }

                        ImGuiListClipper clipper;
                        clipper.Begin(static_cast<int>(app.visible_rows.size()));
                        while (clipper.Step()) {
                            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                                const std::uint32_t id = app.visible_rows[row];
                                const auto& node = app.tree->nodes[id];
                                const std::string name_str(app.tree->name_of(id));
                                const bool is_selected = (id == app.selected_node_id);
                                const float ratio = parent_size > 0
                                                        ? static_cast<float>(static_cast<double>(node.size) / static_cast<double>(parent_size))
                                                        : 0.0f;

                                ImGui::TableNextRow();
                                ImGui::TableSetColumnIndex(0);
                                ImGui::PushID(static_cast<int>(id));

                                const std::uint8_t cat = node.is_dir()
                                                             ? static_cast<std::uint8_t>(hb::disk::FileCategory::Folder)
                                                             : static_cast<std::uint8_t>(hb::disk::classify_extension(name_str));
                                const ImVec2 p = ImGui::GetCursorScreenPos();
                                ImGui::GetWindowDrawList()->AddRectFilled(
                                    ImVec2(p.x + 2.0f, p.y + 4.0f),
                                    ImVec2(p.x + 11.0f, p.y + 13.0f),
                                    category_color(cat, app.dark_theme, false), 2.0f);
                                ImGui::Dummy(ImVec2(15.0f, 1.0f));
                                ImGui::SameLine(0.0f, 2.0f);

                                const std::string row_label = node.is_dir() ? (name_str + "/") : name_str;
                                if (ImGui::Selectable(row_label.c_str(), is_selected,
                                                      ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                                    app.selected_node_id = id;
                                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && node.is_dir()) {
                                        app.drill_to(id);
                                    }
                                }
                                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                                    app.context_node_id = id;
                                    app.selected_node_id = id;
                                    app.open_context_popup = true;
                                }

                                ImGui::TableSetColumnIndex(1);
                                ImGui::ProgressBar(ratio, ImVec2(-1.0f, 14.0f), "");
                                ImGui::TableSetColumnIndex(2);
                                ImGui::TextUnformatted(hb::format_bytes(node.size).c_str());
                                ImGui::TableSetColumnIndex(3);
                                if (node.is_dir()) {
                                    ImGui::TextUnformatted(format_count(static_cast<std::uint64_t>(node.file_count) + node.dir_count).c_str());
                                } else {
                                    ImGui::TextDisabled("1");
                                }
                                ImGui::TableSetColumnIndex(4);
                                ImGui::TextUnformatted(format_pct(node.size, parent_size).c_str());
                                ImGui::PopID();
                            }
                        }
                        ImGui::EndTable();
                    }
                }
                ImGui::EndChild();

                // Splitter
                ImGui::InvisibleButton("##splitter", ImVec2(-1.0f, splitter_h));
                if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
                }
                if (ImGui::IsItemActive()) {
                    app.split_ratio = std::clamp(app.split_ratio + (io.MouseDelta.y / avail_h), 0.18f, 0.82f);
                }
                {
                    const ImVec2 smin = ImGui::GetItemRectMin();
                    const ImVec2 smax = ImGui::GetItemRectMax();
                    const float mid_y = (smin.y + smax.y) * 0.5f;
                    ImGui::GetWindowDrawList()->AddLine(
                        ImVec2(smin.x + 8.0f, mid_y),
                        ImVec2(smax.x - 8.0f, mid_y),
                        ImGui::GetColorU32(ImGuiCol_Separator), 2.0f);
                }

                // Legend strip
                {
                    using hb::disk::FileCategory;
                    static constexpr FileCategory kLegend[] = {
                        FileCategory::Folder, FileCategory::Video, FileCategory::Image,
                        FileCategory::Audio, FileCategory::Archive, FileCategory::Document,
                        FileCategory::Code, FileCategory::Executable, FileCategory::Other
                    };
                    for (std::size_t i = 0; i < std::size(kLegend); ++i) {
                        if (i > 0) ImGui::SameLine(0.0f, 12.0f);
                        const ImVec2 p = ImGui::GetCursorScreenPos();
                        ImGui::GetWindowDrawList()->AddRectFilled(
                            ImVec2(p.x, p.y + 3.0f),
                            ImVec2(p.x + 9.0f, p.y + 12.0f),
                            category_color(static_cast<std::uint8_t>(kLegend[i]), app.dark_theme, false), 2.0f);
                        ImGui::Dummy(ImVec2(11.0f, 1.0f));
                        ImGui::SameLine(0.0f, 2.0f);
                        ImGui::TextDisabled("%s", category_name(static_cast<std::uint8_t>(kLegend[i])));
                    }
                }

                // Treemap
                ImGui::BeginChild("TreemapPane", ImVec2(0.0f, map_h), true, ImGuiWindowFlags_NoScrollbar);
                {
                    const ImVec2 origin = ImGui::GetCursorScreenPos();
                    const ImVec2 size = ImGui::GetContentRegionAvail();
                    app.hovered_tile_node = hb::disk::kInvalidNode;

                    if (app.tree && app.tree->valid(app.current_root_id) && size.x > 8.0f && size.y > 8.0f) {
                        const bool size_changed =
                            std::fabs(size.x - app.cached_map_w) > 1.0f ||
                            std::fabs(size.y - app.cached_map_h) > 1.0f;
                        if (app.cached_map_rev != app.tree_revision ||
                            app.cached_map_root != app.current_root_id ||
                            size_changed) {
                            app.cached_map_rev = app.tree_revision;
                            app.cached_map_root = app.current_root_id;
                            app.cached_map_w = size.x;
                            app.cached_map_h = size.y;
                            app.cached_tiles = hb::disk::compute_treemap(
                                *app.tree, app.current_root_id,
                                hb::disk::Rect{0.0f, 0.0f, size.x, size.y}, 3, 4.0f);
                        }

                        ImDrawList* dl = ImGui::GetWindowDrawList();
                        ImGui::InvisibleButton("##treemap_canvas", size);
                        const bool map_hovered = ImGui::IsItemHovered();
                        const float rel_x = io.MousePos.x - origin.x;
                        const float rel_y = io.MousePos.y - origin.y;
                        const std::uint64_t root_size = app.tree->nodes[app.current_root_id].size;

                        std::uint32_t hit_node = hb::disk::kInvalidNode;
                        if (map_hovered) {
                            for (const auto& tile : app.cached_tiles) {
                                if (tile.rect.contains(rel_x, rel_y)) {
                                    hit_node = tile.node_id;
                                    break;
                                }
                            }
                        }
                        app.hovered_tile_node = hit_node;

                        for (const auto& tile : app.cached_tiles) {
                            const bool is_hov = (tile.node_id == hit_node);
                            const bool is_sel = (tile.node_id == app.selected_node_id);
                            const ImVec2 p0(origin.x + tile.rect.x, origin.y + tile.rect.y);
                            const ImVec2 p1(origin.x + tile.rect.x + tile.rect.w, origin.y + tile.rect.y + tile.rect.h);
                            dl->AddRectFilled(p0, p1, category_color(tile.category, app.dark_theme, is_hov));
                            dl->AddRect(p0, p1,
                                        is_hov ? IM_COL32(255, 255, 255, 240)
                                               : (is_sel ? IM_COL32(255, 230, 120, 220) : IM_COL32(15, 20, 28, 160)),
                                        0.0f, 0, is_hov || is_sel ? 2.0f : 1.0f);

                            if (tile.rect.w >= 68.0f && tile.rect.h >= 24.0f) {
                                const std::string label(app.tree->name_of(tile.node_id));
                                dl->PushClipRect(ImVec2(p0.x + 3.0f, p0.y + 2.0f), ImVec2(p1.x - 3.0f, p1.y - 2.0f), true);
                                dl->AddText(ImVec2(p0.x + 5.0f, p0.y + 4.0f), IM_COL32(0, 0, 0, 150), label.c_str());
                                dl->AddText(ImVec2(p0.x + 4.0f, p0.y + 3.0f), IM_COL32(255, 255, 255, 245), label.c_str());
                                if (tile.rect.h >= 40.0f) {
                                    const std::string sz_str = hb::format_bytes(app.tree->nodes[tile.node_id].size);
                                    dl->AddText(ImVec2(p0.x + 5.0f, p0.y + 21.0f), IM_COL32(0, 0, 0, 140), sz_str.c_str());
                                    dl->AddText(ImVec2(p0.x + 4.0f, p0.y + 20.0f), IM_COL32(240, 245, 252, 230), sz_str.c_str());
                                }
                                dl->PopClipRect();
                            }
                        }

                        if (hit_node != hb::disk::kInvalidNode) {
                            const auto& n = app.tree->nodes[hit_node];
                            ImGui::BeginTooltip();
                            ImGui::TextUnformatted(app.tree->full_path(hit_node).c_str());
                            ImGui::Text("%s  (%s of current view)",
                                        hb::format_bytes(n.size).c_str(),
                                        format_pct(n.size, root_size).c_str());
                            ImGui::EndTooltip();

                            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) app.selected_node_id = hit_node;
                            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                                const std::uint32_t target = n.is_dir() ? hit_node : n.parent;
                                if (app.tree->valid(target)) app.drill_to(target);
                            }
                            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                                app.context_node_id = hit_node;
                                app.selected_node_id = hit_node;
                                app.open_context_popup = true;
                            }
                        } else if (map_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                            app.go_up();
                        }
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ==================== TAB 2: TOP FILES ====================
            if (ImGui::BeginTabItem("Top Files")) {
                app.active_tab = ActiveTab::TopFiles;
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Age filter:");
                ImGui::SameLine();
                static constexpr const char* kAgeLabels[] = {"All ages", "> 90 days", "> 180 days", "> 1 year"};
                ImGui::SetNextItemWidth(120.0f);
                ImGui::Combo("##age_filter", &app.age_filter_idx, kAgeLabels, 4);

                app.refresh_analysis_if_needed();
                const float pane_h = std::max(100.0f, ImGui::GetContentRegionAvail().y - status_bar_h);
                ImGui::BeginChild("TopFilesPane", ImVec2(0.0f, pane_h), true);
                if (!app.tree || app.top_files.empty()) {
                    ImGui::TextDisabled(app.tree ? "No files match the selected age filter."
                                                 : "Scan a folder or drive to inspect the largest files.");
                } else {
                    const std::string filter_str(app.filter_buf);
                    std::vector<hb::disk::FileEntry> filtered;
                    filtered.reserve(app.top_files.size());
                    for (const auto& fe : app.top_files) {
                        if (app.tree->valid(fe.node_id) && !app.tree->nodes[fe.node_id].is_deleted() &&
                            contains_icase(app.tree->name_of(fe.node_id), filter_str)) {
                            filtered.push_back(fe);
                        }
                    }
                    const std::uint64_t root_sz = app.tree->nodes[app.current_root_id].size;
                    if (ImGui::BeginTable("TopFilesTable", 5,
                                          ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                                              ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY |
                                              ImGuiTableFlags_SizingStretchProp)) {
                        ImGui::TableSetupScrollFreeze(0, 1);
                        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 1.8f);
                        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 90.0f);
                        ImGui::TableSetupColumn("%", ImGuiTableColumnFlags_WidthFixed, 56.0f);
                        ImGui::TableSetupColumn("Modified", ImGuiTableColumnFlags_WidthFixed, 92.0f);
                        ImGui::TableSetupColumn("Path", ImGuiTableColumnFlags_WidthStretch, 2.8f);
                        ImGui::TableHeadersRow();

                        ImGuiListClipper clipper;
                        clipper.Begin(static_cast<int>(filtered.size()));
                        while (clipper.Step()) {
                            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                                const auto& fe = filtered[i];
                                const std::string name(app.tree->name_of(fe.node_id));
                                const std::string full = app.tree->full_path(fe.node_id);
                                ImGui::TableNextRow();
                                ImGui::TableSetColumnIndex(0);
                                ImGui::PushID(static_cast<int>(fe.node_id));
                                if (ImGui::Selectable(name.c_str(), fe.node_id == app.selected_node_id,
                                                      ImGuiSelectableFlags_SpanAllColumns)) {
                                    app.selected_node_id = fe.node_id;
                                }
                                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                                    app.context_node_id = fe.node_id;
                                    app.selected_node_id = fe.node_id;
                                    app.open_context_popup = true;
                                }
                                ImGui::TableSetColumnIndex(1);
                                ImGui::TextUnformatted(hb::format_bytes(fe.size).c_str());
                                ImGui::TableSetColumnIndex(2);
                                ImGui::TextUnformatted(format_pct(fe.size, root_sz).c_str());
                                ImGui::TableSetColumnIndex(3);
                                ImGui::TextDisabled("%s", hb::disk::format_unix_date(fe.mtime_unix).c_str());
                                ImGui::TableSetColumnIndex(4);
                                ImGui::TextDisabled("%s", full.c_str());
                                ImGui::PopID();
                            }
                        }
                        ImGui::EndTable();
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ==================== TAB 3: FILE TYPES ====================
            if (ImGui::BeginTabItem("File Types")) {
                app.active_tab = ActiveTab::FileTypes;
                app.refresh_analysis_if_needed();
                const float pane_h = std::max(100.0f, ImGui::GetContentRegionAvail().y - status_bar_h);
                ImGui::BeginChild("FileTypesPane", ImVec2(0.0f, pane_h), true);
                if (!app.tree || app.ext_stats.empty()) {
                    ImGui::TextDisabled("Scan a folder or drive to inspect file-type usage.");
                } else {
                    const std::uint64_t root_sz = app.tree->nodes[app.current_root_id].size;
                    if (ImGui::BeginTable("ExtTable", 6,
                                          ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                                              ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY |
                                              ImGuiTableFlags_SizingStretchProp)) {
                        ImGui::TableSetupScrollFreeze(0, 1);
                        ImGui::TableSetupColumn("Extension", ImGuiTableColumnFlags_WidthFixed, 110.0f);
                        ImGui::TableSetupColumn("Category", ImGuiTableColumnFlags_WidthFixed, 85.0f);
                        ImGui::TableSetupColumn("Usage", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                        ImGui::TableSetupColumn("Total Size", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                        ImGui::TableSetupColumn("Files", ImGuiTableColumnFlags_WidthFixed, 90.0f);
                        ImGui::TableSetupColumn("%", ImGuiTableColumnFlags_WidthFixed, 60.0f);
                        ImGui::TableHeadersRow();

                        ImGuiListClipper clipper;
                        clipper.Begin(static_cast<int>(app.ext_stats.size()));
                        while (clipper.Step()) {
                            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                                const auto& st = app.ext_stats[i];
                                const float ratio = root_sz > 0
                                                        ? static_cast<float>(static_cast<double>(st.total_bytes) / static_cast<double>(root_sz))
                                                        : 0.0f;
                                ImGui::TableNextRow();
                                ImGui::TableSetColumnIndex(0);
                                ImGui::PushID(i);
                                const ImVec2 p = ImGui::GetCursorScreenPos();
                                ImGui::GetWindowDrawList()->AddRectFilled(
                                    ImVec2(p.x + 2.0f, p.y + 4.0f),
                                    ImVec2(p.x + 11.0f, p.y + 13.0f),
                                    category_color(st.category, app.dark_theme, false), 2.0f);
                                ImGui::Dummy(ImVec2(15.0f, 1.0f));
                                ImGui::SameLine(0.0f, 2.0f);
                                if (ImGui::Selectable(st.ext.c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
                                    if (st.ext != "(no ext)") {
                                        std::snprintf(app.filter_buf, sizeof(app.filter_buf), "%s", st.ext.c_str());
                                    }
                                }
                                ImGui::TableSetColumnIndex(1);
                                ImGui::TextDisabled("%s", category_name(st.category));
                                ImGui::TableSetColumnIndex(2);
                                ImGui::ProgressBar(ratio, ImVec2(-1.0f, 14.0f), "");
                                ImGui::TableSetColumnIndex(3);
                                ImGui::TextUnformatted(hb::format_bytes(st.total_bytes).c_str());
                                ImGui::TableSetColumnIndex(4);
                                ImGui::TextUnformatted(format_count(st.file_count).c_str());
                                ImGui::TableSetColumnIndex(5);
                                ImGui::TextUnformatted(format_pct(st.total_bytes, root_sz).c_str());
                                ImGui::PopID();
                            }
                        }
                        ImGui::EndTable();
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ==================== TAB 4: DUPLICATES ====================
            if (ImGui::BeginTabItem("Duplicates")) {
                app.active_tab = ActiveTab::Duplicates;
                const float pane_h = std::max(100.0f, ImGui::GetContentRegionAvail().y - status_bar_h);

                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Min size:");
                ImGui::SameLine();
                static constexpr const char* kMinSizeLabels[] = {"100 KB", "1 MB", "10 MB", "100 MB"};
                ImGui::SetNextItemWidth(100.0f);
                ImGui::Combo("##dup_min", &app.dup_min_size_idx, kMinSizeLabels, 4);

                ImGui::SameLine();
                if (dup_scanning) {
                    if (ImGui::Button("Cancel")) app.dup_scanner.cancel();
                } else {
                    ImGui::BeginDisabled(!app.tree || app.tree->nodes.empty() || scanning);
                    if (ImGui::Button("Find Duplicates")) {
                        app.dup_scanner.start(app.tree, app.current_root_id, app.dup_min_bytes());
                    }
                    ImGui::EndDisabled();
                }

                const auto dsnap = app.dup_scanner.snapshot_progress();
                if (!dup_scanning && !app.dup_groups.empty() && app.tree) {
                    auto auto_select_keep = [&](int mode) {
                        app.dup_selected_ids.clear();
                        for (const auto& g : app.dup_groups) {
                            std::uint32_t keep = hb::disk::kInvalidNode;
                            for (std::uint32_t id : g.node_ids) {
                                if (!app.tree->valid(id) || app.tree->nodes[id].is_deleted()) continue;
                                if (keep == hb::disk::kInvalidNode) { keep = id; continue; }
                                const auto& n = app.tree->nodes[id];
                                const auto& k = app.tree->nodes[keep];
                                if (mode == 0 && n.mtime_unix > k.mtime_unix) keep = id; // newest
                                else if (mode == 1 && n.mtime_unix < k.mtime_unix) keep = id; // oldest
                                else if (mode == 2 && app.tree->full_path(id).size() < app.tree->full_path(keep).size()) keep = id; // shortest
                            }
                            for (std::uint32_t id : g.node_ids) {
                                if (!app.tree->valid(id) || app.tree->nodes[id].is_deleted() || id == keep) continue;
                                const std::string fp = app.tree->full_path(id);
                                if (!hb::disk::is_protected_system_path(fp) && !app.is_excluded_path(fp)) {
                                    app.dup_selected_ids.insert(id);
                                }
                            }
                        }
                    };
                    hb::ui::same_line_wrap(96.0f, 6.0f);
                    if (hb::ui::compact_button("Keep Newest")) auto_select_keep(0);
                    hb::ui::same_line_wrap(92.0f, 4.0f);
                    if (hb::ui::compact_button("Keep Oldest")) auto_select_keep(1);
                    hb::ui::same_line_wrap(100.0f, 4.0f);
                    if (hb::ui::compact_button("Keep Shortest")) auto_select_keep(2);
                    hb::ui::same_line_wrap(92.0f, 4.0f);
                    if (hb::ui::compact_button("Exclusions...")) app.open_exclusions_modal = true;
                    if (!app.dup_selected_ids.empty()) {
                        hb::ui::same_line_wrap(138.0f, 6.0f);
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.24f, 0.26f, 1.0f));
                        char rlbl[64];
                        std::snprintf(rlbl, sizeof(rlbl), "Recycle Selected (%zu)", app.dup_selected_ids.size());
                        if (hb::ui::compact_button(rlbl)) app.open_dup_batch_recycle = true;
                        ImGui::PopStyleColor();
                    }
                }
                if (dsnap.running) {
                    ImGui::SameLine();
                    ImGui::Text("Stage %d/3 · %s candidates · %s checked · %s groups (%s reclaimable)",
                                dsnap.stage,
                                format_count(dsnap.candidates).c_str(),
                                format_count(dsnap.hashed).c_str(),
                                format_count(dsnap.groups_found).c_str(),
                                hb::format_bytes(dsnap.wasted_bytes).c_str());
                } else if (!app.dup_groups.empty()) {
                    std::uint64_t reclaimable = 0;
                    for (const auto& g : app.dup_groups) reclaimable += g.wasted_bytes();
                    ImGui::SameLine();
                    ImGui::Text("%s groups · %s reclaimable",
                                format_count(app.dup_groups.size()).c_str(),
                                hb::format_bytes(reclaimable).c_str());
                }

                ImGui::BeginChild("DuplicatesPane", ImVec2(0.0f, std::max(80.0f, pane_h - ImGui::GetFrameHeightWithSpacing())), true);
                if (!app.tree || app.tree->nodes.empty()) {
                    ImGui::TextDisabled("Scan a folder or drive first, then run Find Duplicates (size -> partial hash -> SHA-256).");
                } else if (app.dup_groups.empty() && !dsnap.running) {
                    ImGui::TextDisabled(dsnap.done ? "No exact duplicate files found above the selected threshold."
                                                   : "Click 'Find Duplicates' to safely detect identical files using 3-stage SHA-256 verification.");
                } else {
                    for (std::size_t gi = 0; gi < app.dup_groups.size(); ++gi) {
                        const auto& g = app.dup_groups[gi];
                        char header[192];
                        std::snprintf(header, sizeof(header), "%s each  x%zu  (reclaimable: %s)  [%s...]###dupg_%zu",
                                      hb::format_bytes(g.file_size).c_str(),
                                      g.node_ids.size(),
                                      hb::format_bytes(g.wasted_bytes()).c_str(),
                                      g.sha256_hex.substr(0, 12).c_str(),
                                      gi);
                        if (ImGui::CollapsingHeader(header, gi < 15 ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
                            for (std::uint32_t id : g.node_ids) {
                                if (!app.tree->valid(id) || app.tree->nodes[id].is_deleted()) continue;
                                const std::string full = app.tree->full_path(id);
                                const bool prot = hb::disk::is_protected_system_path(full);
                                ImGui::PushID(static_cast<int>(id));
                                bool dsel = app.dup_selected_ids.count(id) != 0;
                                ImGui::BeginDisabled(prot);
                                if (ImGui::Checkbox("##dsel", &dsel)) {
                                    if (dsel) app.dup_selected_ids.insert(id);
                                    else app.dup_selected_ids.erase(id);
                                }
                                ImGui::EndDisabled();
                                ImGui::SameLine(0.0f, 4.0f);
                                if (hb::ui::compact_button("Reveal")) {
                                    hb::ui::reveal_in_file_manager(fs_path_from_utf8(full));
                                }
                                ImGui::SameLine();
                                if (hb::ui::compact_button("Triage")) {
                                    app.request_triage(id);
                                }
                                ImGui::SameLine();
                                ImGui::BeginDisabled(prot);
                                if (hb::ui::compact_button("Recycle")) {
                                    app.request_delete(id);
                                }
                                ImGui::EndDisabled();
                                ImGui::SameLine();
                                if (prot) {
                                    ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f), "[Protected]");
                                    ImGui::SameLine();
                                }
                                ImGui::TextUnformatted(full.c_str());
                                ImGui::PopID();
                            }
                        }
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ==================== TAB 5: CLEANUP ====================
            if (ImGui::BeginTabItem("Cleanup")) {
                app.active_tab = ActiveTab::Cleanup;
                const float pane_h = std::max(100.0f, ImGui::GetContentRegionAvail().y - status_bar_h);

                std::uint64_t selected_bytes = 0;
                std::size_t selected_count = 0;
                for (std::size_t i = 0; i < app.cleanup.targets.size() && i < app.cleanup.selected.size(); ++i) {
                    if (app.cleanup.selected[i] && app.cleanup.targets[i].total_bytes > 0) {
                        selected_bytes += app.cleanup.targets[i].total_bytes;
                        ++selected_count;
                    }
                }

                ImGui::BeginDisabled(cleanup_busy);
                if (ImGui::Button("Analyze")) {
                    app.cleanup.start_analyze();
                }
                ImGui::EndDisabled();

                ImGui::SameLine();
                const bool art_busy = app.artifact_running.load(std::memory_order_acquire);
                ImGui::BeginDisabled(art_busy || app.target_path.empty());
                if (ImGui::Button(art_busy ? "Scanning..." : "Scan Dev / Empty")) {
                    app.start_artifact_scan(app.target_path);
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button("Exclusions...")) app.open_exclusions_modal = true;

                ImGui::SameLine();
                ImGui::BeginDisabled(cleanup_busy || selected_count == 0);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.26f, 0.24f, 1.0f));
                if (ImGui::Button("Clean Selected...")) {
                    app.open_cleanup_confirm = true;
                }
                ImGui::PopStyleColor();
                ImGui::EndDisabled();

                ImGui::SameLine();
                if (cleanup_busy) {
                    ImGui::Text("Working... please wait");
                } else if (app.cleanup.analyzed) {
                    ImGui::Text("%s selected across %zu target%s  (cookies, passwords & registry are never touched)",
                                hb::format_bytes(selected_bytes).c_str(),
                                selected_count,
                                selected_count == 1 ? "" : "s");
                } else {
                    ImGui::TextDisabled("Click Analyze to safely preview reclaimable temp, shader, browser & dev caches.");
                }

                ImGui::BeginChild("CleanupPane", ImVec2(0.0f, std::max(80.0f, pane_h - ImGui::GetFrameHeightWithSpacing())), true);
                if (!app.cleanup.analyzed) {
                    ImGui::TextDisabled("Safe Cleanup checks only known rebuildable caches:\n"
                                        "  - Windows Temp & Crash Dumps\n"
                                        "  - Explorer thumbnail caches (thumbcache_*.db only)\n"
                                        "  - DirectX / NVIDIA / AMD GPU shader caches\n"
                                        "  - Browser web caches (cache only - never cookies, logins, or history)\n"
                                        "  - Optional dev caches (npm, pip, NuGet, Cargo) & Recycle Bin");
                } else if (ImGui::BeginTable("CleanupTable", 5,
                                             ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                                                 ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY |
                                                 ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Clean", ImGuiTableColumnFlags_WidthFixed, 54.0f);
                    ImGui::TableSetupColumn("Target", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                    ImGui::TableSetupColumn("Category", ImGuiTableColumnFlags_WidthFixed, 115.0f);
                    ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 95.0f);
                    ImGui::TableSetupColumn("Items", ImGuiTableColumnFlags_WidthFixed, 85.0f);
                    ImGui::TableHeadersRow();

                    for (std::size_t i = 0; i < app.cleanup.targets.size(); ++i) {
                        const auto& t = app.cleanup.targets[i];
                        bool checked = app.cleanup.selected[i];
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::PushID(static_cast<int>(i));
                        if (ImGui::Checkbox("##chk", &checked)) {
                            app.cleanup.selected[i] = checked;
                        }
                        ImGui::TableSetColumnIndex(1);
                        if (ImGui::Selectable(t.name.c_str(), false)) {
                            app.cleanup_preview_title = t.name;
                            app.cleanup_preview_rows = hb::disk::preview_cleanup_target(t, 25);
                            app.open_cleanup_preview = true;
                        }
                        if (ImGui::IsItemHovered()) {
                            ImGui::BeginTooltip();
                            ImGui::TextWrapped("%s", t.description.c_str());
                            for (const auto& p : t.paths) {
                                ImGui::TextDisabled("%s", hb::path_utf8(p).c_str());
                            }
                            ImGui::EndTooltip();
                        }
                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextDisabled("%s", hb::disk::cleanup_category_name(t.category));
                        ImGui::TableSetColumnIndex(3);
                        if (t.total_bytes > 0) {
                            ImGui::TextUnformatted(hb::format_bytes(t.total_bytes).c_str());
                        } else {
                            ImGui::TextDisabled("0 B");
                        }
                        ImGui::TableSetColumnIndex(4);
                        ImGui::TextUnformatted(format_count(t.file_count).c_str());
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }

                if (app.artifact_scanned || !app.artifact_hits.empty()) {
                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme),
                                       "Empty Folders & Dev Build Artifacts (%zu)", app.artifact_hits.size());
                    int recycle_idx = -1;
                    for (int ai = 0; ai < static_cast<int>(app.artifact_hits.size()); ++ai) {
                        const auto& h = app.artifact_hits[ai];
                        ImGui::PushID(8000 + ai);
                        if (hb::ui::compact_button("Recycle")) recycle_idx = ai;
                        ImGui::SameLine();
                        ImGui::TextDisabled("[%s · %s]", h.kind.c_str(), hb::format_bytes(h.bytes).c_str());
                        ImGui::SameLine();
                        ImGui::TextUnformatted(hb::path_utf8(h.path).c_str());
                        ImGui::PopID();
                    }
                    if (recycle_idx >= 0) {
                        std::string err;
                        const std::string rp = hb::path_utf8(app.artifact_hits[recycle_idx].path);
                        if (!hb::disk::is_protected_system_path(rp) && hb::ui::move_to_recycle_bin(rp, &err)) {
                            app.show_toast("Recycled artifact: " + rp);
                            app.artifact_hits.erase(app.artifact_hits.begin() + recycle_idx);
                        } else {
                            app.show_toast("Recycle skipped: " + (err.empty() ? "protected path" : err));
                        }
                    }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ==================== TAB 6: STARTUP ====================
            if (ImGui::BeginTabItem("Startup", nullptr, app.force_tab == 5 ? ImGuiTabItemFlags_SetSelected : 0)) {
                if (app.force_tab == 5) app.force_tab = -1;
                app.active_tab = ActiveTab::Startup;
                if (!app.startup.scanned && !startup_busy) {
                    app.startup.start_scan(app.startup.include_ms_tasks);
                }

                const float pane_h = std::max(100.0f, ImGui::GetContentRegionAvail().y - status_bar_h);

                ImGui::BeginDisabled(startup_busy);
                if (ImGui::Button("Refresh")) {
                    app.startup.start_scan(app.startup.include_ms_tasks);
                }
                ImGui::EndDisabled();

                hb::ui::same_line_wrap(180.0f, 8.0f);
                ImGui::Checkbox("Only Unsigned / Flagged", &app.startup.only_flagged);
                hb::ui::same_line_wrap(175.0f, 8.0f);
                ImGui::Checkbox("Hide Microsoft Signed", &app.startup.hide_microsoft_signed);
                hb::ui::same_line_wrap(170.0f, 8.0f);
                if (ImGui::Checkbox("Show Microsoft Tasks", &app.startup.include_ms_tasks) && !startup_busy) {
                    app.startup.start_scan(app.startup.include_ms_tasks);
                }
                hb::ui::same_line_wrap(100.0f, 8.0f);
                if (hb::ui::compact_button("Save Baseline")) {
                    static constexpr SDL_DialogFileFilter kSnap[] = {{"Startup Baseline", "hbstart"}, {"All files", "*"}};
                    hb::ui::show_save_dialog(on_path_picked, &app.save_startup_base_pick, window, kSnap, 2, "startup_baseline.hbstart");
                }
                hb::ui::same_line_wrap(92.0f, 4.0f);
                if (hb::ui::compact_button("Diff Baseline")) {
                    static constexpr SDL_DialogFileFilter kSnap[] = {{"Startup Baseline", "hbstart"}, {"All files", "*"}};
                    SDL_ShowOpenFileDialog(on_path_picked, &app.diff_startup_base_pick, window, kSnap, 2, nullptr, false);
                }
                hb::ui::same_line_wrap(80.0f, 4.0f);
                if (hb::ui::compact_button("Export CSV")) {
                    static constexpr SDL_DialogFileFilter kCsv[] = {{"CSV files", "csv"}, {"All files", "*"}};
                    hb::ui::show_save_dialog(on_path_picked, &app.save_startup_csv_pick, window, kCsv, 2, "startup_entries.csv");
                }

                std::size_t en_cnt = 0, uns_cnt = 0, miss_cnt = 0;
                for (const auto& e : app.startup.entries) {
                    if (e.enabled) ++en_cnt;
                    if (!e.target_exists) ++miss_cnt;
                    if (e.signature.status == hb::disk::SignatureStatus::Unsigned) ++uns_cnt;
                }
                ImGui::SameLine();
                if (startup_busy) {
                    ImGui::TextDisabled("Scanning & verifying signatures offline...");
                } else {
                    ImGui::Text("%zu entries · %zu enabled · %zu unsigned · %zu missing",
                                app.startup.entries.size(), en_cnt, uns_cnt, miss_cnt);
                }

                ImGui::BeginChild("StartupPane", ImVec2(0.0f, std::max(80.0f, pane_h - ImGui::GetFrameHeightWithSpacing())), true);
                if (app.startup.entries.empty() && !startup_busy) {
                    ImGui::TextDisabled("No startup entries detected.");
                } else if (ImGui::BeginTable("StartupTable", 5,
                                             ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                                                 ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY |
                                                 ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 42.0f);
                    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 1.5f);
                    ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthFixed, 122.0f);
                    ImGui::TableSetupColumn("Signature", ImGuiTableColumnFlags_WidthStretch, 1.6f);
                    ImGui::TableSetupColumn("Target / Command", ImGuiTableColumnFlags_WidthStretch, 2.5f);
                    ImGui::TableHeadersRow();

                    const std::string filter_str(app.filter_buf);
                    for (int i = 0; i < static_cast<int>(app.startup.entries.size()); ++i) {
                        auto& e = app.startup.entries[i];
                        const bool is_flagged = !e.target_exists ||
                                                e.suspicious_location ||
                                                e.signature.status == hb::disk::SignatureStatus::Unsigned ||
                                                e.signature.status == hb::disk::SignatureStatus::SignedUntrusted;
                        const bool is_ms_signed = (e.signature.status == hb::disk::SignatureStatus::SignedValid &&
                                                   contains_icase(e.signature.signer, "microsoft"));
                        if (app.startup.hide_microsoft_signed && is_ms_signed &&
                            e.target_exists && !e.suspicious_location) {
                            continue;
                        }
                        if (app.startup.only_flagged && !is_flagged) continue;
                        if (!filter_str.empty() &&
                            !contains_icase(e.name, filter_str) &&
                            !contains_icase(e.command, filter_str) &&
                            !contains_icase(e.signature.signer, filter_str)) {
                            continue;
                        }

                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::PushID(i);

                        const bool locked_admin = e.requires_admin && !app.elevated;
                        ImGui::BeginDisabled(!e.can_toggle || locked_admin);
                        bool en = e.enabled;
                        if (ImGui::Checkbox("##en", &en)) {
                            std::string err;
                            if (hb::disk::set_startup_entry_enabled(e, en, &err)) {
                                e.enabled = en;
                                app.show_toast((en ? "Enabled: " : "Disabled: ") + e.name);
                            } else {
                                app.show_toast("Toggle failed: " + err);
                            }
                        }
                        ImGui::EndDisabled();
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                            if (!e.can_toggle) {
                                ImGui::SetTooltip("Read-only entry type (RunOnce or Scheduled Task).");
                            } else if (locked_admin) {
                                ImGui::SetTooltip("Requires Admin (click Admin (MFT) in toolbar to relaunch elevated).");
                            } else {
                                ImGui::SetTooltip("Toggles via Windows StartupApproved (synced with Task Manager).");
                            }
                        }

                        ImGui::TableSetColumnIndex(1);
                        if (ImGui::Selectable(e.name.c_str(), false, ImGuiSelectableFlags_SpanAllColumns)) {
                            app.startup.context_index = i;
                        }
                        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                            app.startup.context_index = i;
                            app.startup.open_context_popup = true;
                        }

                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextDisabled("%s", hb::disk::startup_source_name(e.source));

                        ImGui::TableSetColumnIndex(3);
                        if (!e.target_exists) {
                            ImGui::TextColored(ImVec4(0.95f, 0.36f, 0.34f, 1.0f), "Missing Target");
                        } else if (e.signature.status == hb::disk::SignatureStatus::SignedValid) {
                            ImGui::TextColored(ImVec4(0.28f, 0.82f, 0.48f, 1.0f), "Signed%s%s",
                                               e.signature.signer.empty() ? "" : " - ",
                                               e.signature.signer.c_str());
                        } else if (e.signature.status == hb::disk::SignatureStatus::Unsigned) {
                            ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f), "Unsigned");
                        } else if (e.signature.status == hb::disk::SignatureStatus::SignedUntrusted) {
                            ImGui::TextColored(ImVec4(0.95f, 0.36f, 0.34f, 1.0f), "Untrusted");
                        } else {
                            ImGui::TextDisabled("%s", e.signature.detail.empty() ? "Unknown" : e.signature.detail.c_str());
                        }
                        if (e.suspicious_location) {
                            ImGui::SameLine();
                            ImGui::TextColored(ImVec4(0.98f, 0.56f, 0.22f, 1.0f), "[Suspicious Path]");
                        }

                        ImGui::TableSetColumnIndex(4);
                        ImGui::TextDisabled("%s", e.command.c_str());
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ==================== TAB 7: INSTALLED APPS ====================
            if (ImGui::BeginTabItem("Installed", nullptr, app.force_tab == 6 ? ImGuiTabItemFlags_SetSelected : 0)) {
                if (app.force_tab == 6) app.force_tab = -1;
                app.active_tab = ActiveTab::Installed;
                if (!app.installed_loaded) {
                    app.installed_apps = hb::disk::enumerate_installed_apps();
                    app.installed_loaded = true;
                }
                if (ImGui::Button("Refresh List")) {
                    app.installed_apps = hb::disk::enumerate_installed_apps();
                }
                ImGui::SameLine();
                ImGui::Text("%zu installed applications (sorted by estimated size)", app.installed_apps.size());

                const float pane_h = std::max(100.0f, ImGui::GetContentRegionAvail().y - status_bar_h);
                ImGui::BeginChild("InstalledPane", ImVec2(0.0f, pane_h), true);
                if (ImGui::BeginTable("InstalledTable", 5,
                                      ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY |
                                          ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Application", ImGuiTableColumnFlags_WidthStretch, 2.2f);
                    ImGui::TableSetupColumn("Publisher", ImGuiTableColumnFlags_WidthStretch, 1.4f);
                    ImGui::TableSetupColumn("Version", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                    ImGui::TableSetupColumn("Est. Size", ImGuiTableColumnFlags_WidthFixed, 92.0f);
                    ImGui::TableSetupColumn("Installed", ImGuiTableColumnFlags_WidthFixed, 88.0f);
                    ImGui::TableHeadersRow();

                    const std::string filter_str(app.filter_buf);
                    for (std::size_t i = 0; i < app.installed_apps.size(); ++i) {
                        const auto& a = app.installed_apps[i];
                        if (!filter_str.empty() &&
                            !contains_icase(a.name, filter_str) &&
                            !contains_icase(a.publisher, filter_str)) continue;
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::PushID(static_cast<int>(i));
                        ImGui::Selectable(a.name.c_str(), false, ImGuiSelectableFlags_SpanAllColumns);
                        if (ImGui::BeginPopupContextItem("AppCtx")) {
                            if (!a.install_location.empty() && ImGui::MenuItem("Reveal Install Folder")) {
                                hb::ui::reveal_in_file_manager(fs_path_from_utf8(a.install_location));
                            }
                            if (ImGui::MenuItem("Copy Name")) ImGui::SetClipboardText(a.name.c_str());
                            ImGui::EndPopup();
                        }
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextDisabled("%s", a.publisher.c_str());
                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextDisabled("%s", a.version.c_str());
                        ImGui::TableSetColumnIndex(3);
                        if (a.estimated_bytes > 0) ImGui::TextUnformatted(hb::format_bytes(a.estimated_bytes).c_str());
                        else ImGui::TextDisabled("-");
                        ImGui::TableSetColumnIndex(4);
                        ImGui::TextDisabled("%s", a.install_date.c_str());
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }

        if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F1)) app.open_shortcuts = true;

        // Exclusions Modal
        if (app.open_exclusions_modal) {
            ImGui::OpenPopup("ExclusionsModal");
            app.open_exclusions_modal = false;
        }
        if (ImGui::BeginPopupModal("ExclusionsModal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Excluded Path Substrings (semicolon-separated):");
            ImGui::TextDisabled("Matching paths are skipped by duplicate auto-selection & dev/empty artifact scans.");
            ImGui::SetNextItemWidth(480.0f);
            ImGui::InputText("##excl", app.exclusions_buf, sizeof(app.exclusions_buf));
            if (ImGui::Button("Done", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        // Cleanup Preview Modal
        if (app.open_cleanup_preview) {
            ImGui::OpenPopup("CleanupPreviewModal");
            app.open_cleanup_preview = false;
        }
        if (ImGui::BeginPopupModal("CleanupPreviewModal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Top 25 Files in: %s", app.cleanup_preview_title.c_str());
            ImGui::Separator();
            ImGui::BeginChild("CPList", ImVec2(680.0f, 280.0f), true);
            if (app.cleanup_preview_rows.empty()) {
                ImGui::TextDisabled("No individual files to preview (empty or Recycle Bin).");
            } else {
                for (const auto& f : app.cleanup_preview_rows) {
                    ImGui::Text("%-10s  %s", hb::format_bytes(f.bytes).c_str(), hb::path_utf8(f.path).c_str());
                }
            }
            ImGui::EndChild();
            if (ImGui::Button("Close", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        // Startup Diff Modal
        if (app.open_startup_diff_modal) {
            ImGui::OpenPopup("StartupDiffModal");
            app.open_startup_diff_modal = false;
        }
        if (ImGui::BeginPopupModal("StartupDiffModal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Startup Changes vs. Baseline (%zu)", app.startup_diff_rows.size());
            ImGui::Separator();
            ImGui::BeginChild("SDList", ImVec2(700.0f, 280.0f), true);
            if (app.startup_diff_rows.empty()) {
                ImGui::TextDisabled("No startup changes detected.");
            } else {
                for (const auto& d : app.startup_diff_rows) {
                    const ImVec4 col = (d.status == "ADDED") ? hb::ui::warn_fg(app.dark_theme)
                                     : (d.status == "REMOVED") ? hb::ui::ok_fg(app.dark_theme)
                                                               : hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme);
                    ImGui::TextColored(col, "[%s]", d.status.c_str());
                    ImGui::SameLine(96.0f);
                    ImGui::Text("%s (%s) - %s", d.name.c_str(), d.source.c_str(), d.detail.c_str());
                }
            }
            ImGui::EndChild();
            if (ImGui::Button("Close", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        // Batch Duplicate Recycle Modal
        if (app.open_dup_batch_recycle) {
            ImGui::OpenPopup("DupBatchRecycleModal");
            app.open_dup_batch_recycle = false;
        }
        if (ImGui::BeginPopupModal("DupBatchRecycleModal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Move %zu selected duplicate files to Recycle Bin? (Recoverable)", app.dup_selected_ids.size());
            ImGui::Separator();
            if (ImGui::Button("Move All to Recycle Bin", ImVec2(190, 0)) && app.tree) {
                int moved = 0, failed = 0;
                for (std::uint32_t id : app.dup_selected_ids) {
                    if (!app.tree->valid(id) || app.tree->nodes[id].is_deleted()) continue;
                    std::string err;
                    if (hb::ui::move_to_recycle_bin(fs_path_from_utf8(app.tree->full_path(id)), &err)) {
                        app.tree->mark_deleted_and_recompute(id);
                        app.remove_deleted_from_dups(id);
                        ++moved;
                    } else {
                        ++failed;
                    }
                }
                app.dup_selected_ids.clear();
                app.invalidate_views();
                app.show_toast("Recycled " + std::to_string(moved) + " duplicate(s)" +
                               (failed > 0 ? (" (" + std::to_string(failed) + " skipped).") : "."));
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        static constexpr hb::ui::ShortcutEntry kSweepKeys[] = {
            {"F1", "Show keyboard shortcuts"},
            {"Esc", "Close active modal"},
        };
        hb::ui::draw_shortcuts_modal(app.open_shortcuts, "HazardBytes Sweep", kSweepKeys, std::size(kSweepKeys));

        // Snapshot Diff Modal
        if (app.open_snap_diff_modal) {
            ImGui::OpenPopup("SnapshotDiffModal");
            app.open_snap_diff_modal = false;
        }
        if (ImGui::BeginPopupModal("SnapshotDiffModal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("What Ate My Disk? - Folder Growth vs. Snapshot (%zu changes)", app.snap_diff_rows.size());
            ImGui::Separator();
            ImGui::BeginChild("SnapDiffList", ImVec2(660.0f, 300.0f), true);
            if (app.snap_diff_rows.empty()) {
                ImGui::TextDisabled("No folder size changes >= 1 MB detected.");
            } else {
                for (const auto& g : app.snap_diff_rows) {
                    const bool grew = g.delta_bytes > 0;
                    const std::uint64_t mag = static_cast<std::uint64_t>(grew ? g.delta_bytes : -g.delta_bytes);
                    ImGui::TextColored(grew ? ImVec4(0.95f, 0.45f, 0.40f, 1.0f) : ImVec4(0.32f, 0.82f, 0.50f, 1.0f),
                                       "%c%s", grew ? '+' : '-', hb::format_bytes(mag).c_str());
                    ImGui::SameLine(100.0f);
                    ImGui::TextUnformatted(g.path.c_str());
                }
            }
            ImGui::EndChild();
            if (ImGui::Button("Close", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        // Startup Context Menu
        if (app.startup.open_context_popup) {
            ImGui::OpenPopup("StartupContext");
            app.startup.open_context_popup = false;
        }
        if (ImGui::BeginPopup("StartupContext")) {
            if (app.startup.context_index >= 0 &&
                app.startup.context_index < static_cast<int>(app.startup.entries.size())) {
                auto& e = app.startup.entries[app.startup.context_index];
                if (e.target_exists && ImGui::MenuItem("Reveal Target in Explorer")) {
                    hb::ui::reveal_in_file_manager(fs_path_from_utf8(e.executable_path));
                }
                if (e.target_exists && ImGui::MenuItem("Properties / Security Triage...")) {
                    std::error_code sz_ec;
                    const auto sz = std::filesystem::file_size(fs_path_from_utf8(e.executable_path), sz_ec);
                    app.triage.start(e.executable_path, e.name, sz_ec ? 0 : sz, 0);
                }
                if (ImGui::MenuItem("Copy Command")) {
                    ImGui::SetClipboardText(e.command.c_str());
                    app.show_toast("Copied command to clipboard.");
                }
                if (e.can_toggle && (!e.requires_admin || app.elevated)) {
                    ImGui::Separator();
                    if (ImGui::MenuItem(e.enabled ? "Disable at Startup" : "Enable at Startup")) {
                        std::string err;
                        if (hb::disk::set_startup_entry_enabled(e, !e.enabled, &err)) {
                            e.enabled = !e.enabled;
                            app.show_toast((e.enabled ? "Enabled: " : "Disabled: ") + e.name);
                        } else {
                            app.show_toast("Toggle failed: " + err);
                        }
                    }
                }
            }
            ImGui::EndPopup();
        }

        // Shared Context Menu
        if (app.open_context_popup) {
            ImGui::OpenPopup("NodeContext");
            app.open_context_popup = false;
        }
        if (ImGui::BeginPopup("NodeContext")) {
            if (app.tree && app.tree->valid(app.context_node_id)) {
                const auto& node = app.tree->nodes[app.context_node_id];
                const std::string full = app.tree->full_path(app.context_node_id);
                if (node.is_dir() && ImGui::MenuItem("Drill Into Folder")) {
                    app.drill_to(app.context_node_id);
                }
                if (ImGui::MenuItem("Reveal in Explorer")) {
                    hb::ui::reveal_in_file_manager(fs_path_from_utf8(full));
                }
                if (ImGui::MenuItem("Open")) {
                    hb::ui::open_path(fs_path_from_utf8(full));
                }
                if (ImGui::MenuItem("Copy Path")) {
                    ImGui::SetClipboardText(full.c_str());
                }
                if (!node.is_dir() && ImGui::MenuItem("Properties / Security Triage...")) {
                    app.request_triage(app.context_node_id);
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Move to Recycle Bin...")) {
                    app.request_delete(app.context_node_id);
                }
            }
            ImGui::EndPopup();
        }

        // Confirm Cleanup Modal
        if (app.open_cleanup_confirm) {
            ImGui::OpenPopup("ConfirmCleanup");
            app.open_cleanup_confirm = false;
        }
        if (ImGui::BeginPopupModal("ConfirmCleanup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Clean the selected cache targets?");
            ImGui::Separator();
            std::uint64_t total_sel = 0;
            for (std::size_t i = 0; i < app.cleanup.targets.size() && i < app.cleanup.selected.size(); ++i) {
                if (app.cleanup.selected[i] && app.cleanup.targets[i].total_bytes > 0) {
                    const auto& t = app.cleanup.targets[i];
                    total_sel += t.total_bytes;
                    ImGui::BulletText("%s  (%s)", t.name.c_str(), hb::format_bytes(t.total_bytes).c_str());
                }
            }
            ImGui::Spacing();
            ImGui::Text("Total to clean: %s  (in-use files are skipped automatically)",
                        hb::format_bytes(total_sel).c_str());
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.24f, 0.26f, 1.0f));
            if (ImGui::Button("Clean Now", ImVec2(140, 0))) {
                app.cleanup.start_clean();
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0))) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        // Offline File Triage Modal
        if (app.triage.open_popup) {
            ImGui::OpenPopup("FileTriageModal");
            app.triage.open_popup = false;
        }
        if (ImGui::BeginPopupModal("FileTriageModal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted(app.triage.name.c_str());
            ImGui::Separator();
            ImGui::TextWrapped("Path: %s", app.triage.path.c_str());
            ImGui::Text("Size: %s (%s bytes)   |   Modified: %s",
                        hb::format_bytes(app.triage.size).c_str(),
                        format_count(app.triage.size).c_str(),
                        hb::disk::format_unix_date(app.triage.mtime_unix).c_str());
            ImGui::Text("Protected OS Path: %s", app.triage.is_protected ? "Yes (delete blocked)" : "No");
            ImGui::Spacing();

            bool done = false;
            std::string sha;
            hb::disk::SignatureInfo sig{};
            {
                std::lock_guard<std::mutex> lock(app.triage.mutex);
                done = app.triage.done;
                sha = app.triage.sha256;
                sig = app.triage.sig;
            }

            if (!done) {
                ImGui::TextDisabled("Checking offline Authenticode signature & computing SHA-256...");
            } else {
                ImVec4 sig_col(0.75f, 0.78f, 0.82f, 1.0f);
                if (sig.status == hb::disk::SignatureStatus::SignedValid) {
                    sig_col = ImVec4(0.28f, 0.82f, 0.48f, 1.0f);
                } else if (sig.status == hb::disk::SignatureStatus::Unsigned) {
                    sig_col = ImVec4(0.95f, 0.72f, 0.25f, 1.0f);
                } else if (sig.status == hb::disk::SignatureStatus::SignedUntrusted) {
                    sig_col = ImVec4(0.95f, 0.36f, 0.34f, 1.0f);
                }
                ImGui::TextColored(sig_col, "Signature: %s%s%s",
                                   hb::disk::signature_status_name(sig.status),
                                   sig.signer.empty() ? "" : " - ",
                                   sig.signer.c_str());
                if (!sig.detail.empty()) {
                    ImGui::TextDisabled("%s", sig.detail.c_str());
                }
                ImGui::Spacing();
                ImGui::Text("SHA-256: %s", sha.empty() ? "(read failed)" : sha.c_str());
                ImGui::Spacing();

                if (!sha.empty()) {
                    if (ImGui::Button("Copy SHA-256")) {
                        ImGui::SetClipboardText(sha.c_str());
                        app.show_toast("Copied SHA-256 to clipboard.");
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Look Up Hash on VirusTotal")) {
                        const std::string url = "https://www.virustotal.com/gui/file/" + sha;
                        SDL_OpenURL(url.c_str());
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Opens your browser to look up the hash only - never uploads the file.");
                    }
                    ImGui::SameLine();
                }
            }

            if (ImGui::Button("Close", ImVec2(100, 0))) {
                app.triage.cancel_flag.store(true, std::memory_order_relaxed);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        // Safety-First Recycle Bin Confirmation Modal
        if (app.open_delete_modal) {
            ImGui::OpenPopup("ConfirmRecycle");
            app.open_delete_modal = false;
        }
        if (ImGui::BeginPopupModal("ConfirmRecycle", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            if (app.delete_is_protected) {
                ImGui::TextColored(ImVec4(0.95f, 0.40f, 0.36f, 1.0f), "Protected System Path");
                ImGui::Separator();
                ImGui::TextWrapped("For safety, HazardBytes blocks deleting Windows system paths, Program Files, top-level drive roots, or core OS files:");
                ImGui::Spacing();
                ImGui::TextUnformatted(app.delete_path.c_str());
                ImGui::Spacing();
                if (ImGui::Button("Close", ImVec2(120, 0))) ImGui::CloseCurrentPopup();
            } else if (app.tree && app.tree->valid(app.delete_node_id)) {
                const auto& node = app.tree->nodes[app.delete_node_id];
                ImGui::TextUnformatted("Move this item to the Recycle Bin? (Recoverable)");
                ImGui::Separator();
                ImGui::TextWrapped("%s", app.delete_path.c_str());
                ImGui::Spacing();
                ImGui::Text("Size: %s   |   Items: %s",
                            hb::format_bytes(node.size).c_str(),
                            format_count(node.is_dir() ? (static_cast<std::uint64_t>(node.file_count) + node.dir_count) : 1).c_str());
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.24f, 0.26f, 1.0f));
                if (ImGui::Button("Move to Recycle Bin", ImVec2(180, 0))) {
                    std::string err;
                    if (hb::ui::move_to_recycle_bin(fs_path_from_utf8(app.delete_path), &err)) {
                        app.tree->mark_deleted_and_recompute(app.delete_node_id);
                        app.remove_deleted_from_dups(app.delete_node_id);
                        if (app.selected_node_id == app.delete_node_id) {
                            app.selected_node_id = hb::disk::kInvalidNode;
                        }
                        app.invalidate_views();
                        app.show_toast("Moved to Recycle Bin.");
                    } else {
                        app.show_toast("Recycle failed: " + err);
                    }
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopStyleColor();
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        // --- Status Bar ---
        ImGui::Separator();
        {
            const auto snap = app.scanner.snapshot_progress();
            if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
            if (!app.toast_message.empty() && ImGui::GetTime() < app.toast_expire_time) {
                ImGui::TextColored(hb::ui::accent_fg(hb::ui::kAccentSweep, app.dark_theme), "%s", app.toast_message.c_str());
            } else if (snap.running) {
                ImGui::Text("Scanning... %s files · %s dirs · %s · %.1fs",
                            format_count(snap.files_scanned).c_str(),
                            format_count(snap.dirs_scanned).c_str(),
                            hb::format_bytes(snap.bytes_scanned).c_str(),
                            snap.elapsed_sec);
                if (!snap.current_path.empty()) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("  %s", snap.current_path.c_str());
                }
            } else if (app.tree && !app.tree->nodes.empty()) {
                const auto& root = app.tree->nodes[0];
                ImGui::Text("[%s]  %s files · %s folders · %s · %.2fs",
                            scan_method_name(app.tree->method),
                            format_count(root.file_count).c_str(),
                            format_count(root.dir_count).c_str(),
                            hb::format_bytes(root.size).c_str(),
                            app.tree->elapsed_sec);
                if (app.tree->error_count > 0) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("(%s skipped/denied)", format_count(app.tree->error_count).c_str());
                }
            } else {
                ImGui::TextDisabled("Ready · %s mode", app.portable ? "Portable" : "Installed");
            }
            if (hb::ui::fonts().mono) ImGui::PopFont();
        }

        ImGui::End();

        ImGui::Render();
        unsigned char cr = 17, cg = 18, cb = 21;
        hb::ui::get_clear_rgb(app.dark_theme, cr, cg, cb);
        SDL_SetRenderDrawColor(renderer, cr, cg, cb, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);

        ++frame_counter;
        if (!screenshot_path.empty() && !scanning && frame_counter >= 6) {
            hb::ui::save_renderer_png(renderer, screenshot_path);
            running = false;
        }
        if (screenshot_path.empty()) SDL_RenderPresent(renderer);
    }

    if (screenshot_path.empty()) {
        prefs.set_bool("dark_theme", app.dark_theme);
        prefs.set_string("exclusions", app.exclusions_buf);
        hb::ui::save_window(window, prefs);
        prefs.save(prefs_path);
    }

    app.artifact_cancel.store(true, std::memory_order_relaxed);
    if (app.artifact_worker.joinable()) app.artifact_worker.join();
    app.dup_scanner.cancel();
    app.scanner.cancel();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
