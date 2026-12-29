#include "hb/disk/analysis.hpp"
#include "hb/disk/cleanup.hpp"
#include "hb/disk/scanner.hpp"
#include "hb/disk/startup.hpp"
#include "hb/disk/triage.hpp"
#include "hb/hash.hpp"
#include "hb/portable.hpp"
#include "hb/version.hpp"
#include "hb/toolbox/catalog.hpp"
#include "hb/toolbox/downloader.hpp"
#include "hb/ui/platform.hpp"
#include "hb/ui/screenshot.hpp"
#include "hb/ui/theme.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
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

std::string format_count(std::uint64_t n) {
    std::string s = std::to_string(n);
    std::string out;
    out.reserve(s.size() + s.size() / 3);
    const std::size_t len = s.size();
    for (std::size_t i = 0; i < len; ++i) {
        if (i > 0 && (len - i) % 3 == 0) out.push_back(',');
        out.push_back(s[i]);
    }
    return out;
}

struct AppJobState {
    std::atomic<bool> running{false};
    std::atomic<bool> cancel_flag{false};
    hb::toolbox::DownloadProgress progress;
    std::mutex mutex;
    std::string status_text;
    bool has_done_msg = false;
    std::string done_msg;
    std::thread worker;

    ~AppJobState() {
        cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    }

    void start_download(const hb::toolbox::AppCatalogEntry& app, bool portable) {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        cancel_flag.store(false, std::memory_order_relaxed);
        progress.reset();
        {
            std::lock_guard<std::mutex> lock(mutex);
            status_text = "Downloading " + app.name + "...";
            has_done_msg = false;
        }
        running.store(true, std::memory_order_release);

        const auto dest_dir = hb::toolbox::managed_app_dir(app.id, portable);
        worker = std::thread([this, app, dest_dir]() {
            const auto res = hb::toolbox::download_app_with_deps(
                app, dest_dir, &cancel_flag, &progress);
            {
                std::lock_guard<std::mutex> lock(mutex);
                done_msg = res.ok
                               ? ("Downloaded & verified " + app.name +
                                  (app.extra_files.empty() ? "" : " (+ dependencies)"))
                               : ("Download failed: " + res.error);
                has_done_msg = true;
                status_text.clear();
            }
            running.store(false, std::memory_order_release);
        });
    }

    void start_run_once(const hb::toolbox::AppCatalogEntry& app, const std::filesystem::path& local_exe) {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        cancel_flag.store(false, std::memory_order_relaxed);
        progress.reset();
        {
            std::lock_guard<std::mutex> lock(mutex);
            status_text = "Running " + app.name + " ephemerally (auto-cleans on close)...";
            has_done_msg = false;
        }
        running.store(true, std::memory_order_release);

        worker = std::thread([this, app, local_exe]() {
            const auto res = hb::toolbox::run_once_ephemeral(
                app, local_exe, app.download_url, app.sha256, "", &cancel_flag, &progress);
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!res.launched) {
                    done_msg = "Run Once failed: " + res.error;
                } else if (res.cleaned_up) {
                    done_msg = app.name + " closed - temporary files removed (zero trace).";
                } else {
                    done_msg = app.name + " closed (some temp files may still be releasing).";
                }
                has_done_msg = true;
                status_text.clear();
            }
            running.store(false, std::memory_order_release);
        });
    }
};

struct QuickCleanupState {
    std::vector<hb::disk::CleanupTarget> targets;
    std::atomic<bool> running{false};
    std::atomic<bool> cancel_flag{false};
    std::mutex mutex;
    bool has_result = false;
    bool has_report = false;
    std::vector<hb::disk::CleanupTarget> pending_targets;
    hb::disk::CleanupReport pending_report{};
    bool analyzed = false;
    std::thread worker;

    ~QuickCleanupState() {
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
                std::lock_guard<std::mutex> lock(mutex);
                pending_targets = std::move(list);
                has_result = true;
            }
            running.store(false, std::memory_order_release);
        });
    }

    void start_clean_default_safe() {
        if (running.load()) return;
        std::vector<hb::disk::CleanupTarget> safe_list;
        for (const auto& t : targets) {
            if (t.default_selected && t.total_bytes > 0) safe_list.push_back(t);
        }
        if (safe_list.empty()) return;
        if (worker.joinable()) worker.join();
        cancel_flag.store(false, std::memory_order_relaxed);
        running.store(true, std::memory_order_release);
        worker = std::thread([this, safe_list = std::move(safe_list)]() {
            hb::disk::CleanupReport total{};
            for (const auto& t : safe_list) {
                const auto r = hb::disk::clean_target(t, &cancel_flag);
                total.bytes_freed += r.bytes_freed;
                total.files_removed += r.files_removed;
                total.files_skipped += r.files_skipped;
            }
            auto updated = hb::disk::discover_cleanup_targets();
            hb::disk::analyze_cleanup_targets(updated, &cancel_flag);
            {
                std::lock_guard<std::mutex> lock(mutex);
                pending_report = total;
                has_report = true;
                pending_targets = std::move(updated);
                has_result = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

struct QuickStartupState {
    std::vector<hb::disk::StartupEntry> entries;
    std::atomic<bool> running{false};
    std::atomic<bool> cancel_flag{false};
    std::mutex mutex;
    bool has_result = false;
    std::vector<hb::disk::StartupEntry> pending;
    bool scanned = false;
    std::thread worker;

    ~QuickStartupState() {
        cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    }

    void start() {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        cancel_flag.store(false, std::memory_order_relaxed);
        running.store(true, std::memory_order_release);
        worker = std::thread([this]() {
            auto list = hb::disk::enumerate_startup_entries(false);
            hb::disk::verify_startup_signatures(list, &cancel_flag);
            {
                std::lock_guard<std::mutex> lock(mutex);
                pending = std::move(list);
                has_result = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

struct QuickTriageState {
    std::string path;
    std::uint64_t size = 0;
    std::string sha256;
    hb::disk::SignatureInfo sig{};
    bool done = false;
    std::atomic<bool> running{false};
    std::atomic<bool> cancel_flag{false};
    std::mutex mutex;
    std::thread worker;

    ~QuickTriageState() {
        cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    }

    void start(std::string file_path) {
        cancel_flag.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
        path = std::move(file_path);
        std::error_code ec;
        size = std::filesystem::file_size(fs_path_from_utf8(path), ec);
        if (ec) size = 0;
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
            const auto s = hb::disk::verify_authenticode_offline(p);
            const auto h = hb::sha256_file_hex(p, &cancel_flag);
            {
                std::lock_guard<std::mutex> lock(mutex);
                sig = s;
                sha256 = h;
                done = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

struct ToolboxState {
    bool portable = false;
    bool dark_theme = true;
    std::filesystem::path exe_dir;
    std::filesystem::path custom_repo_dir;
    std::vector<hb::toolbox::AppCatalogEntry> catalog;

    AppJobState job;
    hb::disk::Scanner quick_scanner;
    std::shared_ptr<const hb::disk::ScanTree> quick_tree;
    std::uint64_t seen_scan_gen = 0;

    QuickCleanupState quick_cleanup;
    bool open_clean_confirm = false;
    QuickStartupState quick_startup;
    QuickTriageState quick_triage;

    std::atomic<bool> update_checking{false};
    std::mutex update_mutex;
    bool has_update_result = false;
    std::string latest_tag;
    std::thread update_worker;

    PendingPathPick repo_pick;
    PendingPathPick usb_kit_pick;
    PendingPathPick scan_folder_pick;
    PendingPathPick triage_file_pick;

    std::string toast_msg;
    double toast_until = 0.0;

    ~ToolboxState() {
        if (update_worker.joinable()) update_worker.join();
    }

    void start_update_check() {
        if (update_checking.load()) return;
        if (update_worker.joinable()) update_worker.join();
        update_checking.store(true, std::memory_order_release);
        update_worker = std::thread([this]() {
            const std::string tag = hb::toolbox::fetch_latest_release_tag();
            {
                std::lock_guard<std::mutex> lock(update_mutex);
                latest_tag = tag;
                has_update_result = true;
            }
            update_checking.store(false, std::memory_order_release);
        });
    }

    void show_toast(std::string msg, double secs = 5.0) {
        toast_msg = std::move(msg);
        toast_until = ImGui::GetTime() + secs;
    }
};

} // namespace

int main(int argc, char** argv) {
    ToolboxState app;
    app.portable = hb::is_portable_mode(argc, argv);
    app.exe_dir = hb::get_executable_dir();
    app.catalog = hb::toolbox::default_catalog();

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        return 1;
    }

    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    app.repo_pick.wake_event = wake_evt;
    app.usb_kit_pick.wake_event = wake_evt;
    app.scan_folder_pick.wake_event = wake_evt;
    app.triage_file_pick.wake_event = wake_evt;

    std::string title = "HazardBytes Toolbox";
    if (app.portable) title += " [Portable]";

    std::string screenshot_path;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) continue;
        const std::string_view arg(argv[i]);
        if (arg == "--light") { app.dark_theme = false; continue; }
        if (arg == "--screenshot" && i + 1 < argc) { screenshot_path = argv[++i]; continue; }
    }

    SDL_Window* window = SDL_CreateWindow(
        title.c_str(), 1120, 740, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window == nullptr) {
        SDL_Quit();
        return 1;
    }
    SDL_SetWindowMinimumSize(window, 940, 660);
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
    hb::ui::apply_theme(app.dark_theme, hb::ui::kAccentToolbox);

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    bool running = true;
    bool needs_redraw = true;
    bool was_busy = false;
    int idle_frames = screenshot_path.empty() ? 2 : 8;
    int frame_counter = 0;

    while (running) {
        const bool job_busy = app.job.running.load(std::memory_order_acquire);
        const bool scan_busy = app.quick_scanner.is_running();
        const bool clean_busy = app.quick_cleanup.running.load(std::memory_order_acquire);
        const bool startup_busy = app.quick_startup.running.load(std::memory_order_acquire);
        const bool triage_busy = app.quick_triage.running.load(std::memory_order_acquire);
        const bool busy = job_busy || scan_busy || clean_busy || startup_busy || triage_busy;

        SDL_Event ev;
        if (screenshot_path.empty()
                ? SDL_WaitEventTimeout(&ev, (busy || idle_frames > 0) ? 16 : 250)
                : SDL_PollEvent(&ev)) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT) running = false;
                else if (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                         ev.window.windowID == SDL_GetWindowID(window)) running = false;
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        // Dialog results
        auto take_pick = [](PendingPathPick& p) -> std::string {
            std::lock_guard<std::mutex> lock(p.mutex);
            if (!p.has_value) return {};
            p.has_value = false;
            return std::move(p.path);
        };
        if (std::string repo = take_pick(app.repo_pick); !repo.empty()) {
            app.custom_repo_dir = fs_path_from_utf8(repo);
            app.show_toast("Local repo folder set: " + repo);
            needs_redraw = true;
        }
        if (std::string kit_dir = take_pick(app.usb_kit_pick); !kit_dir.empty()) {
            const std::filesystem::path self_exe = argv[0] ? fs_path_from_utf8(argv[0]) : (app.exe_dir / "hb_toolbox.exe");
            const auto r = hb::toolbox::export_offline_usb_kit(
                app.catalog, self_exe, app.exe_dir, app.portable, app.custom_repo_dir, fs_path_from_utf8(kit_dir));
            app.show_toast(r.ok
                               ? ("Exported Offline USB Kit (" + std::to_string(r.files_copied) + " files incl. portable.flag).")
                               : ("USB Kit export failed: " + r.error), 6.0);
            needs_redraw = true;
        }
        {
            std::lock_guard<std::mutex> lock(app.update_mutex);
            if (app.has_update_result) {
                app.has_update_result = false;
                if (app.latest_tag.empty()) {
                    app.show_toast("Update check offline or unavailable (GitHub unreachable).");
                } else {
                    const std::string cur = std::string("v") + hb::kVersion;
                    app.show_toast(app.latest_tag == cur
                                       ? ("Up to date (" + cur + ").")
                                       : ("Latest release: " + app.latest_tag + " (current: " + cur + ")."), 7.0);
                }
                needs_redraw = true;
            }
        }
        if (std::string folder = take_pick(app.scan_folder_pick); !folder.empty()) {
            app.quick_scanner.start(folder);
            needs_redraw = true;
        }
        if (std::string f = take_pick(app.triage_file_pick); !f.empty()) {
            app.quick_triage.start(f);
            needs_redraw = true;
        }

        // Background job completion
        {
            std::lock_guard<std::mutex> lock(app.job.mutex);
            if (app.job.has_done_msg) {
                app.show_toast(app.job.done_msg, 6.0);
                app.job.has_done_msg = false;
                needs_redraw = true;
            }
        }
        const std::uint64_t sgen = app.quick_scanner.generation();
        if (sgen != app.seen_scan_gen) {
            app.seen_scan_gen = sgen;
            app.quick_tree = app.quick_scanner.result();
            needs_redraw = true;
        }
        {
            std::lock_guard<std::mutex> lock(app.quick_cleanup.mutex);
            if (app.quick_cleanup.has_result) {
                app.quick_cleanup.targets = std::move(app.quick_cleanup.pending_targets);
                app.quick_cleanup.has_result = false;
                app.quick_cleanup.analyzed = true;
                needs_redraw = true;
            }
            if (app.quick_cleanup.has_report) {
                const auto r = app.quick_cleanup.pending_report;
                app.quick_cleanup.has_report = false;
                char buf[160];
                std::snprintf(buf, sizeof(buf), "Quick Clean freed %s (%s removed, %s skipped).",
                              hb::format_bytes(r.bytes_freed).c_str(),
                              format_count(r.files_removed).c_str(),
                              format_count(r.files_skipped).c_str());
                app.show_toast(buf, 6.0);
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(app.quick_startup.mutex);
            if (app.quick_startup.has_result) {
                app.quick_startup.entries = std::move(app.quick_startup.pending);
                app.quick_startup.has_result = false;
                app.quick_startup.scanned = true;
                needs_redraw = true;
            }
        }

        if (busy || was_busy) needs_redraw = true;
        was_busy = busy;
        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("HazardBytesToolboxRoot", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        // Header bar
        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Launcher, Verified Downloader & Zero-Install Quick Run";
            hb::ui::draw_brand_header("Toolbox", sub.c_str(), hb::ui::kAccentToolbox, app.portable, app.dark_theme);
        }

        const float status_h = ImGui::GetFrameHeight() + 10.0f;

        if (ImGui::BeginTabBar("ToolboxTabs")) {
            // ==================== TAB 1: APPS ====================
            if (ImGui::BeginTabItem("Apps (Launch & Run Once)")) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Offline repo folder:");
                ImGui::SameLine();
                if (ImGui::Button("Pick Repo Folder...")) {
                    SDL_ShowOpenFolderDialog(on_path_picked, &app.repo_pick, window,
                                             app.custom_repo_dir.empty() ? nullptr : app.custom_repo_dir.string().c_str(), false);
                }
                if (!app.custom_repo_dir.empty()) {
                    ImGui::SameLine();
                    ImGui::TextUnformatted(app.custom_repo_dir.string().c_str());
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Clear")) app.custom_repo_dir.clear();
                }
                hb::ui::same_line_wrap(145.0f, 8.0f);
                if (ImGui::Button("Export USB Kit...")) {
                    SDL_ShowOpenFolderDialog(on_path_picked, &app.usb_kit_pick, window, nullptr, false);
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Copies Toolbox, all ready apps, companion DLLs & portable.flag to a folder/USB drive.");
                }
                hb::ui::same_line_wrap(120.0f, 6.0f);
                const bool chk_busy = app.update_checking.load(std::memory_order_acquire);
                ImGui::BeginDisabled(chk_busy);
                if (ImGui::Button(chk_busy ? "Checking..." : "Check Updates")) {
                    app.start_update_check();
                }
                ImGui::EndDisabled();
                if (!app.latest_tag.empty()) {
                    hb::ui::same_line_wrap(130.0f, 8.0f);
                    const bool is_new = (app.latest_tag != (std::string("v") + hb::kVersion));
                    hb::ui::draw_badge(is_new ? ("NEW: " + app.latest_tag).c_str() : "UP TO DATE",
                                       is_new ? hb::ui::kHazardAmber : hb::ui::ok_fg(app.dark_theme),
                                       app.dark_theme);
                }

                if (job_busy) {
                    std::string st;
                    {
                        std::lock_guard<std::mutex> lock(app.job.mutex);
                        st = app.job.status_text;
                    }
                    ImGui::Spacing();
                    ImGui::TextColored(ImVec4(0.45f, 0.78f, 1.0f, 1.0f), "%s", st.c_str());
                    const std::uint64_t got = app.job.progress.bytes_received.load();
                    const std::uint64_t tot = app.job.progress.total_bytes.load();
                    if (tot > 0) {
                        ImGui::ProgressBar(static_cast<float>(static_cast<double>(got) / static_cast<double>(tot)),
                                           ImVec2(320.0f, 14.0f));
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Cancel")) app.job.cancel_flag.store(true);
                }

                ImGui::Spacing();
                const float list_h = std::max(160.0f, ImGui::GetContentRegionAvail().y - status_h);
                const float card_h = std::clamp((list_h - 28.0f) / 3.0f, 146.0f, 162.0f);
                ImGui::BeginChild("AppCards", ImVec2(0.0f, list_h), false,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                const auto& f = hb::ui::fonts();
                const ImVec4 app_accent = hb::ui::kHazardAmber;

                ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0f, 4.0f));
                if (ImGui::BeginTable("AppGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
                    for (std::size_t i = 0; i < app.catalog.size(); ++i) {
                        if (i % 2 == 0) ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(static_cast<int>(i % 2));

                        const auto& entry = app.catalog[i];
                        const auto local_exe = hb::toolbox::find_local_app_exe(
                            entry, app.exe_dir, app.portable, app.custom_repo_dir);
                        const bool has_local = !local_exe.empty();
                        const bool has_remote = !entry.download_url.empty();

                        ImGui::PushID(static_cast<int>(i));
                        const ImVec2 card_pos = ImGui::GetCursorScreenPos();
                        const float card_w = ImGui::GetContentRegionAvail().x;

                        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 11.0f));
                        ImGui::BeginChild("Card", ImVec2(card_w, card_h), true,
                                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

                        // Row 1: Monospace index tag + bold title + version + right-aligned status pill
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
                        ImGui::TextColored(hb::ui::accent_fg(app_accent, app.dark_theme), "%02zu", i + 1);
                        if (f.mono) ImGui::PopFont();
                        ImGui::SameLine(0.0f, 8.0f);
                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 2.0f);
                        if (f.bold) ImGui::PushFont(f.bold);
                        ImGui::TextUnformatted(entry.name.c_str());
                        if (f.bold) ImGui::PopFont();
                        ImGui::SameLine(0.0f, 8.0f);
                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2.0f);
                        ImGui::TextDisabled("v%s", entry.version.c_str());

                        const char* status_txt = "MISSING";
                        ImVec4 status_col = hb::ui::warn_fg(app.dark_theme);
                        if (entry.coming_soon) { status_txt = "SOON"; status_col = hb::ui::muted_fg(app.dark_theme); }
                        else if (has_local)    { status_txt = "READY"; status_col = hb::ui::ok_fg(app.dark_theme); }
                        else if (has_remote)   { status_txt = "DOWNLOAD"; status_col = hb::ui::kHazardAmber; }

                        const float badge_est_w = ImGui::CalcTextSize(status_txt).x + 14.0f;
                        const float badge_x = ImGui::GetWindowContentRegionMax().x - badge_est_w;
                        if (badge_x > ImGui::GetCursorPosX()) ImGui::SameLine(badge_x);
                        else ImGui::SameLine();
                        ImGui::SetCursorPosY(12.0f);
                        hb::ui::draw_badge(status_txt, status_col, app.dark_theme);

                        ImGui::Spacing();
                        // Row 2: Description wrapped cleanly
                        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_Text));
                        ImGui::TextWrapped("%s", entry.tagline.c_str());
                        ImGui::PopStyleColor();

                        // Row 3: Monospace path / hint anchored near bottom above buttons
                        ImGui::SetCursorPosY(card_h - 64.0f);
                        if (f.mono) ImGui::PushFont(f.mono);
                        if (has_local) {
                            ImGui::TextColored(hb::ui::muted_fg(app.dark_theme), "%s", local_exe.filename().string().c_str());
                            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", local_exe.string().c_str());
                        } else {
                            ImGui::TextDisabled("%s", entry.exe_name.c_str());
                        }
                        if (f.mono) ImGui::PopFont();

                        // Row 4: Action buttons anchored at card bottom
                        ImGui::SetCursorPosY(card_h - 40.0f);
                        ImGui::BeginDisabled(!has_local || job_busy);
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(app_accent.x, app_accent.y, app_accent.z, app.dark_theme ? 0.22f : 0.20f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(app_accent.x, app_accent.y, app_accent.z, app.dark_theme ? 0.38f : 0.34f));
                        if (ImGui::Button("Launch", ImVec2(84.0f, 0.0f))) {
                            std::string err;
                            if (!hb::toolbox::launch_process(local_exe, app.portable ? "--portable" : "", false, &err)) {
                                app.show_toast("Launch failed: " + err);
                            }
                        }
                        ImGui::PopStyleColor(2);
                        ImGui::SameLine(0.0f, 6.0f);
                        if (ImGui::Button("Run Once")) {
                            app.job.start_run_once(entry, local_exe);
                        }
                        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                            ImGui::SetTooltip("Copies to a temporary folder, runs in --portable mode, and deletes everything when closed.");
                        }
                        ImGui::SameLine(0.0f, 6.0f);
                        if (ImGui::Button("Reveal")) {
                            hb::ui::reveal_in_file_manager(local_exe);
                        }
                        ImGui::EndDisabled();

                        if (has_remote && !has_local) {
                            ImGui::SameLine(0.0f, 6.0f);
                            ImGui::BeginDisabled(job_busy);
                            if (ImGui::Button("Download")) {
                                app.job.start_download(entry, app.portable);
                            }
                            ImGui::EndDisabled();
                        }

                        ImGui::EndChild();
                        ImGui::PopStyleVar();
                        hb::ui::draw_card_accent_bar(card_pos, ImVec2(card_pos.x + card_w, card_pos.y + card_h), app_accent, 3.0f);
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::PopStyleVar();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            // ==================== TAB 2: QUICK RUN (NO INSTALL) ====================
            if (ImGui::BeginTabItem("Quick Run (No Install)")) {
                ImGui::TextDisabled("Instant 1-time tools built directly into Toolbox - zero extra downloads, zero installs, 100%% offline.");
                ImGui::Spacing();

                const float area_h = std::max(160.0f, ImGui::GetContentRegionAvail().y - status_h);
                const float col_h = std::max(160.0f, (area_h - 14.0f) * 0.5f);

                if (ImGui::BeginTable("QuickGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
                    // --- Top Left: Quick Cleanup ---
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::BeginChild("QClean", ImVec2(0.0f, col_h), true);
                    ImGui::Text("Quick Cache Cleanup");
                    ImGui::Separator();
                    ImGui::BeginDisabled(clean_busy);
                    if (ImGui::Button("Analyze Caches")) app.quick_cleanup.start_analyze();
                    ImGui::EndDisabled();

                    std::uint64_t safe_bytes = 0;
                    for (const auto& t : app.quick_cleanup.targets) {
                        if (t.default_selected) safe_bytes += t.total_bytes;
                    }
                    if (app.quick_cleanup.analyzed && safe_bytes > 0) {
                        ImGui::SameLine();
                        ImGui::BeginDisabled(clean_busy);
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.26f, 0.24f, 1.0f));
                        if (ImGui::Button("Clean Safe...")) app.open_clean_confirm = true;
                        ImGui::PopStyleColor();
                        ImGui::EndDisabled();
                    }
                    if (clean_busy) {
                        ImGui::TextDisabled("Working...");
                    } else if (app.quick_cleanup.analyzed) {
                        ImGui::Text("Default safe reclaimable: %s", hb::format_bytes(safe_bytes).c_str());
                        for (const auto& t : app.quick_cleanup.targets) {
                            if (t.total_bytes > 0) {
                                ImGui::BulletText("%s: %s", t.name.c_str(), hb::format_bytes(t.total_bytes).c_str());
                            }
                        }
                    } else {
                        ImGui::TextDisabled("Previews Temp, Crash Dumps, Thumbnails, GPU Shaders & cache-only Browser caches.");
                    }
                    ImGui::EndChild();

                    // --- Top Right: Quick Folder Scan ---
                    ImGui::TableSetColumnIndex(1);
                    ImGui::BeginChild("QScan", ImVec2(0.0f, col_h), true);
                    ImGui::Text("Quick Folder Scan");
                    ImGui::Separator();
                    if (scan_busy) {
                        if (ImGui::Button("Cancel Scan")) app.quick_scanner.cancel();
                        const auto sp = app.quick_scanner.snapshot_progress();
                        ImGui::Text("Scanning... %s files · %s", format_count(sp.files_scanned).c_str(),
                                    hb::format_bytes(sp.bytes_scanned).c_str());
                    } else {
                        if (ImGui::Button("Pick Folder...")) {
                            SDL_ShowOpenFolderDialog(on_path_picked, &app.scan_folder_pick, window, nullptr, false);
                        }
                        if (app.quick_tree && !app.quick_tree->nodes.empty()) {
                            const auto& root = app.quick_tree->nodes[0];
                            ImGui::Text("%s · %s files · %.2fs", hb::format_bytes(root.size).c_str(),
                                        format_count(root.file_count).c_str(), app.quick_tree->elapsed_sec);
                            auto kids = app.quick_tree->children_of(0);
                            const std::size_t show = std::min<std::size_t>(kids.size(), 8);
                            for (std::size_t i = 0; i < show; ++i) {
                                const auto& n = app.quick_tree->nodes[kids[i]];
                                ImGui::BulletText("%s  %s%s", hb::format_bytes(n.size).c_str(),
                                                  std::string(app.quick_tree->name_of(kids[i])).c_str(),
                                                  n.is_dir() ? "/" : "");
                            }
                        } else {
                            ImGui::TextDisabled("Instantly measures any folder and lists its largest items.");
                        }
                    }
                    ImGui::EndChild();

                    // --- Bottom Left: Quick Startup Audit ---
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::BeginChild("QStartup", ImVec2(0.0f, col_h), true);
                    ImGui::Text("Quick Startup Audit (Read-Only)");
                    ImGui::Separator();
                    ImGui::BeginDisabled(startup_busy);
                    if (ImGui::Button("Audit Startup")) app.quick_startup.start();
                    ImGui::EndDisabled();
                    if (startup_busy) {
                        ImGui::TextDisabled("Verifying startup signatures offline...");
                    } else if (app.quick_startup.scanned) {
                        std::size_t uns = 0, miss = 0;
                        for (const auto& e : app.quick_startup.entries) {
                            if (!e.target_exists) ++miss;
                            if (e.signature.status == hb::disk::SignatureStatus::Unsigned) ++uns;
                        }
                        ImGui::Text("%zu entries · %zu unsigned · %zu missing",
                                    app.quick_startup.entries.size(), uns, miss);
                        for (const auto& e : app.quick_startup.entries) {
                            ImGui::BulletText("%s %s (%s)", e.enabled ? "[ON]" : "[OFF]",
                                              e.name.c_str(),
                                              hb::disk::signature_status_name(e.signature.status));
                        }
                    } else {
                        ImGui::TextDisabled("Checks Run keys, Startup folders & tasks with offline Authenticode checks.");
                    }
                    ImGui::EndChild();

                    // --- Bottom Right: Quick File Triage ---
                    ImGui::TableSetColumnIndex(1);
                    ImGui::BeginChild("QTriage", ImVec2(0.0f, col_h), true);
                    ImGui::Text("Quick File Triage (Offline)");
                    ImGui::Separator();
                    ImGui::BeginDisabled(triage_busy);
                    if (ImGui::Button("Pick File...")) {
                        SDL_ShowOpenFileDialog(on_path_picked, &app.triage_file_pick, window, nullptr, 0, nullptr, false);
                    }
                    ImGui::EndDisabled();
                    if (triage_busy) {
                        ImGui::TextDisabled("Checking signature & computing SHA-256...");
                    } else if (!app.quick_triage.path.empty()) {
                        std::lock_guard<std::mutex> lock(app.quick_triage.mutex);
                        if (app.quick_triage.done) {
                            ImGui::TextWrapped("%s", app.quick_triage.path.c_str());
                            ImGui::Text("Size: %s   |   Signature: %s%s%s",
                                        hb::format_bytes(app.quick_triage.size).c_str(),
                                        hb::disk::signature_status_name(app.quick_triage.sig.status),
                                        app.quick_triage.sig.signer.empty() ? "" : " - ",
                                        app.quick_triage.sig.signer.c_str());
                            ImGui::TextWrapped("SHA-256: %s", app.quick_triage.sha256.c_str());
                            if (!app.quick_triage.sha256.empty()) {
                                if (ImGui::SmallButton("Copy SHA-256")) {
                                    ImGui::SetClipboardText(app.quick_triage.sha256.c_str());
                                    app.show_toast("Copied SHA-256.");
                                }
                                ImGui::SameLine();
                                if (ImGui::SmallButton("VirusTotal Lookup")) {
                                    SDL_OpenURL(("https://www.virustotal.com/gui/file/" + app.quick_triage.sha256).c_str());
                                }
                            }
                        }
                    } else {
                        ImGui::TextDisabled("Verify digital signature & SHA-256 of any exe/dll/file offline (never uploads).");
                    }
                    ImGui::EndChild();

                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }

        // Confirm Quick Clean modal
        if (app.open_clean_confirm) {
            ImGui::OpenPopup("ConfirmQuickClean");
            app.open_clean_confirm = false;
        }
        if (ImGui::BeginPopupModal("ConfirmQuickClean", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Clean default safe cache targets? (Cookies, logins & registry are never touched)");
            ImGui::Separator();
            std::uint64_t total_safe = 0;
            for (const auto& t : app.quick_cleanup.targets) {
                if (t.default_selected && t.total_bytes > 0) {
                    total_safe += t.total_bytes;
                    ImGui::BulletText("%s (%s)", t.name.c_str(), hb::format_bytes(t.total_bytes).c_str());
                }
            }
            ImGui::Spacing();
            ImGui::Text("Total: %s (in-use files are safely skipped)", hb::format_bytes(total_safe).c_str());
            ImGui::Spacing();
            if (ImGui::Button("Clean Now", ImVec2(120, 0))) {
                app.quick_cleanup.start_clean_default_safe();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        // Status bar
        ImGui::Separator();
        if (!app.toast_msg.empty() && ImGui::GetTime() < app.toast_until) {
            ImGui::TextColored(ImVec4(0.55f, 0.85f, 0.98f, 1.0f), "%s", app.toast_msg.c_str());
        } else {
            ImGui::TextDisabled("Ready · %s mode · All Quick Run tools work 100%% offline",
                                app.portable ? "Portable" : "Installed");
        }

        ImGui::End();

        ImGui::Render();
        unsigned char cr = 17, cg = 18, cb = 21;
        hb::ui::get_clear_rgb(app.dark_theme, cr, cg, cb);
        SDL_SetRenderDrawColor(renderer, cr, cg, cb, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);

        ++frame_counter;
        if (!screenshot_path.empty() && frame_counter >= 5) {
            hb::ui::save_renderer_png(renderer, screenshot_path);
            running = false;
        }
        if (screenshot_path.empty()) SDL_RenderPresent(renderer);
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
