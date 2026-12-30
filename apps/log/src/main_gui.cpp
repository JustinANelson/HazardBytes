#include "hb/log/log_reader.hpp"
#include "hb/files.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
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
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr hb::ui::ShortcutEntry kLogShortcuts[] = {
    {"F1",     "Toggle keyboard shortcut sheet"},
    {"Ctrl+O", "Open log file"},
    {"Ctrl+F", "Focus filter box"},
    {"Ctrl+G", "Focus jump-to-line box"},
    {"T",      "Toggle live Tail"},
};

ImVec4 rgba_to_vec4(std::uint32_t c) {
    return ImVec4(((c >> 24) & 0xFFu) / 255.0f,
                  ((c >> 16) & 0xFFu) / 255.0f,
                  ((c >> 8) & 0xFFu) / 255.0f,
                  (c & 0xFFu) / 255.0f);
}

std::string format_size(std::uint64_t bytes) {
    char buf[48];
    if (bytes >= (1ULL << 30)) std::snprintf(buf, sizeof(buf), "%.2f GB", bytes / 1073741824.0);
    else if (bytes >= (1ULL << 20)) std::snprintf(buf, sizeof(buf), "%.2f MB", bytes / 1048576.0);
    else if (bytes >= 1024) std::snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    else std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    return buf;
}

struct PendingOpenPick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_open_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* p = static_cast<PendingOpenPick*>(userdata);
    if (!p || !filelist || !filelist[0] || !filelist[0][0]) return;
    {
        std::lock_guard<std::mutex> lock(p->mutex);
        p->path = filelist[0];
        p->has_value = true;
    }
    SDL_Event ev{};
    ev.type = p->wake_event;
    SDL_PushEvent(&ev);
}

std::filesystem::path write_demo_log() {
    const auto p = std::filesystem::temp_directory_path() / "hb_log_demo.log";
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << "2026-12-29 17:10:01.012 [INFO]  server.boot     HazardBytes homelab stack starting (profile=prod)\n";
    out << "2026-12-29 17:10:01.148 [DEBUG] config.loader   Loaded 14 service definitions from /etc/stack/services.yaml\n";
    out << "2026-12-29 17:10:01.309 [INFO]  net.listener    Bound reverse proxy on 0.0.0.0:443 (TLS 1.3)\n";
    out << "2026-12-29 17:10:02.004 [INFO]  db.pool         PostgreSQL pool ready (min=4, max=20)\n";
    out << "2026-12-29 17:10:04.512 [WARN]  disk.smart      Pool vault-zfs scrub scheduled in 6h (last=0 errors)\n";
    out << "2026-12-29 17:10:06.120 [DEBUG] mqtt.bridge     Subscribed to sensors/+/state (QoS 1)\n";
    out << "2026-12-29 17:10:08.441 [INFO]  http.access     request={\"method\":\"POST\",\"path\":\"/api/v1/telemetry\",\"status\":200,\"latency_ms\":14,\"client\":{\"ip\":\"192.168.1.42\",\"agent\":\"hb_net/0.1.0-alpha.7\"},\"payload\":{\"cpu_pct\":12.4,\"mem_mb\":342,\"temp_c\":48.2}}\n";
    out << "2026-12-29 17:10:11.882 [ERROR] worker.backup   Snapshot upload failed for target=nas-vault (retry 1/3): connection reset\n";
    out << "2026-12-29 17:10:13.005 [WARN]  worker.backup   Retrying snapshot transfer using resume offset=104857600\n";
    out << "2026-12-29 17:10:15.229 [INFO]  worker.backup   Snapshot completed successfully (verified sha256=8f3c...a91b)\n";
    out << "2026-12-29 17:10:16.710 [INFO]  dns.pihole      Blocked 142 queries in last 5m (cache_hit_rate=64.2%)\n";
    out << "2026-12-29 17:10:18.902 [DEBUG] scheduler       Next health sweep in 30s\n";
    out << "2026-12-29 17:10:19.115 [ERROR] printer.snmp    Timeout polling 192.168.1.58:161 (device offline)\n";
    out << "2026-12-29 17:10:20.001 [INFO]  http.access     {\"method\":\"GET\",\"path\":\"/healthz\",\"status\":200,\"uptime_s\":19}\n";
    return p;
}

struct LogApp {
    bool portable = false;
    bool dark_theme = true;
    bool show_shortcuts = false;
    hb::log::LogFile file;
    std::vector<hb::log::HighlightRule> rules = hb::log::default_highlight_rules();

    bool tail_enabled = false;
    bool auto_scroll = true;
    bool scroll_to_bottom = false;
    std::chrono::steady_clock::time_point last_poll = std::chrono::steady_clock::now();

    char filter_buf[256]{};
    bool filter_regex = false;
    bool filter_case = false;
    bool filter_only = false;
    bool bookmarks_only = false;
    std::atomic<bool> filter_running{false};
    std::atomic<bool> filter_cancel{false};
    std::thread filter_thread;
    std::mutex filter_mutex;
    std::vector<std::size_t> filtered_indices;
    std::string filter_error;
    bool filter_active = false;

    std::set<std::size_t> bookmarks;
    std::size_t selected_line = 0;
    bool has_selection = false;
    std::string selected_raw;
    std::string selected_json;
    bool selected_is_json = false;

    char jump_buf[32]{};
    int pending_jump_row = -1;
    bool focus_filter = false;
    bool focus_jump = false;

    std::string toast_msg;
    double toast_until = 0.0;
    SDL_EventType wake_event = SDL_EVENT_USER;

    void show_toast(std::string msg, double secs = 4.0) {
        toast_msg = std::move(msg);
        toast_until = ImGui::GetTime() + secs;
    }

    void join_filter() {
        filter_cancel.store(true);
        if (filter_thread.joinable()) filter_thread.join();
        filter_running.store(false);
    }

    void open_file(const std::filesystem::path& path) {
        join_filter();
        std::string err;
        if (!file.open(path, &err)) {
            show_toast(err.empty() ? "Failed to open file." : err);
            return;
        }
        bookmarks.clear();
        filtered_indices.clear();
        filter_active = false;
        filter_error.clear();
        has_selection = false;
        selected_raw.clear();
        selected_json.clear();
        selected_is_json = false;
        if (auto_scroll && tail_enabled) scroll_to_bottom = true;
    }

    void select_line(std::size_t line_idx) {
        selected_line = line_idx;
        has_selection = true;
        selected_raw = file.read_line(line_idx);
        selected_is_json = hb::log::try_pretty_print_json(selected_raw, selected_json);
    }

    void apply_filter() {
        join_filter();
        filter_error.clear();
        if (!file.is_open() || filter_buf[0] == '\0') {
            filter_active = false;
            std::lock_guard<std::mutex> lock(filter_mutex);
            filtered_indices.clear();
            return;
        }
        const std::string q = filter_buf;
        const bool cs = filter_case;
        const bool rx = filter_regex;
        filter_cancel.store(false);
        filter_running.store(true);
        filter_active = true;
        filter_thread = std::thread([this, q, cs, rx]() {
            std::string err;
            auto res = hb::log::filter_lines(file, q, cs, rx, &filter_cancel, &err);
            {
                std::lock_guard<std::mutex> lock(filter_mutex);
                filtered_indices = std::move(res);
                filter_error = std::move(err);
            }
            filter_running.store(false);
            SDL_Event ev{};
            ev.type = wake_event;
            SDL_PushEvent(&ev);
        });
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

    LogApp app;
    app.portable = hb::is_portable_mode(argc, argv);
    const auto prefs_path = hb::resolve_config_dir("Log", app.portable) / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    app.dark_theme = prefs.get_bool("dark_theme", true);
    const int init_w = std::clamp(prefs.get_int("win_w", 1220), 900, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 760), 580, 1600);

    bool demo_verify = false;
    std::string screenshot_path;
    std::string initial_file;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") demo_verify = true;
        else if (a == "--light") app.dark_theme = false;
        else if (a == "--portable") continue;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
        else if (a[0] != '-') initial_file = argv[i];
    }

    if (demo_verify) {
        const auto demo_path = write_demo_log();
        app.open_file(demo_path);
        app.tail_enabled = true;
        app.bookmarks.insert(6);
        app.bookmarks.insert(7);
        app.select_line(6); // JSON telemetry entry
    } else if (!initial_file.empty()) {
        app.open_file(std::filesystem::path(initial_file));
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    app.wake_event = wake_evt;
    PendingOpenPick open_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Log v") + hb::kVersion + (app.portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), init_w, init_h,
                                          SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 900, 580);
    if (screenshot_path.empty()) hb::ui::restore_window(window, prefs);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software") : nullptr;
    if (!renderer && window) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) { SDL_Quit(); return 1; }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(app.dark_theme, hb::ui::kAccentLog);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    bool running = true;
    bool needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 8;
    int frame_counter = 0;

    while (running) {
        const bool f_busy = app.filter_running.load();
        const bool has_toast = !app.toast_msg.empty() && ImGui::GetTime() < app.toast_until;

        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : ((f_busy || idle_frames > 0)
                                       ? SDL_WaitEventTimeout(&ev, 24)
                                       : ((app.tail_enabled && app.file.is_open()) || has_toast)
                                             ? SDL_WaitEventTimeout(&ev, 350)
                                             : SDL_WaitEvent(&ev));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT) running = false;
                else if (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                         ev.window.windowID == SDL_GetWindowID(window)) running = false;
                else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                } else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data) {
                    app.open_file(std::filesystem::path(ev.drop.data));
                } else if (ev.type == SDL_EVENT_KEY_DOWN) {
                    const bool ctrl = (ev.key.mod & SDL_KMOD_CTRL) != 0;
                    if (ev.key.key == SDLK_F1) app.show_shortcuts = !app.show_shortcuts;
                    else if (ctrl && ev.key.key == SDLK_O) {
                        SDL_ShowOpenFileDialog(on_open_picked, &open_pick, window, nullptr, 0, nullptr, false);
                    } else if (ctrl && ev.key.key == SDLK_F) app.focus_filter = true;
                    else if (ctrl && ev.key.key == SDLK_G) app.focus_jump = true;
                    else if (ev.key.key == SDLK_T && !io.WantTextInput) {
                        app.tail_enabled = !app.tail_enabled;
                    }
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        // Open dialog completion
        {
            std::string picked;
            {
                std::lock_guard<std::mutex> lock(open_pick.mutex);
                if (open_pick.has_value) {
                    open_pick.has_value = false;
                    picked = std::move(open_pick.path);
                }
            }
            if (!picked.empty()) {
                app.open_file(std::filesystem::path(picked));
                needs_redraw = true;
            }
        }

        // Tail check
        if (app.tail_enabled && app.file.is_open() && !demo_verify) {
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - app.last_poll).count() >= 400) {
                app.last_poll = now;
                bool truncated = false;
                if (app.file.check_for_updates(truncated)) {
                    if (truncated) {
                        app.bookmarks.clear();
                        app.show_toast("Log file truncated/rotated - re-indexed.");
                    }
                    if (app.auto_scroll) app.scroll_to_bottom = true;
                    needs_redraw = true;
                }
            }
        }

        if (f_busy) needs_redraw = true;
        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("HazardBytesLogRoot", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion +
                                    "  -  Multi-GB Log Viewer, Live Tail, Regex Filter & JSON Inspector";
            hb::ui::draw_brand_header("Log", sub.c_str(), hb::ui::kAccentLog, app.portable, app.dark_theme);
        }

        const auto& f = hb::ui::fonts();
        const float status_h = ImGui::GetFrameHeight() + 8.0f;

        // Top toolbar row 1
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(hb::ui::kHazardAmber.x, hb::ui::kHazardAmber.y,
                                                      hb::ui::kHazardAmber.z, app.dark_theme ? 0.28f : 0.24f));
        if (ImGui::Button("Open Log...")) {
            SDL_ShowOpenFileDialog(on_open_picked, &open_pick, window, nullptr, 0, nullptr, false);
        }
        ImGui::PopStyleColor();

        hb::ui::same_line_wrap(68.0f, 6.0f);
        ImGui::Checkbox("Tail", &app.tail_enabled);
        if (app.tail_enabled && app.file.is_open()) {
            ImGui::SameLine(0.0f, 4.0f);
            hb::ui::draw_badge("TAILING", hb::ui::ok_fg(app.dark_theme), app.dark_theme);
        }
        hb::ui::same_line_wrap(100.0f, 8.0f);
        ImGui::Checkbox("Auto-Scroll", &app.auto_scroll);
        hb::ui::same_line_wrap(118.0f, 8.0f);
        ImGui::Checkbox("Bookmarks Only", &app.bookmarks_only);

        hb::ui::same_line_wrap(165.0f, 12.0f);
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Line:");
        ImGui::SameLine();
        if (app.focus_jump) { ImGui::SetKeyboardFocusHere(); app.focus_jump = false; }
        ImGui::SetNextItemWidth(76.0f);
        const bool jump_enter = ImGui::InputText("##JumpLine", app.jump_buf, sizeof(app.jump_buf),
                                                 ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0.0f, 4.0f);
        if (ImGui::Button("Go") || jump_enter) {
            const long long target = std::atoll(app.jump_buf);
            if (target >= 1 && static_cast<std::size_t>(target) <= app.file.line_count()) {
                app.pending_jump_row = static_cast<int>(target - 1);
                app.select_line(static_cast<std::size_t>(target - 1));
            }
        }

        // Toolbar row 2: Filter + Highlight toggles
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Filter:");
        ImGui::SameLine();
        if (app.focus_filter) { ImGui::SetKeyboardFocusHere(); app.focus_filter = false; }
        ImGui::SetNextItemWidth(240.0f);
        const bool filt_enter = ImGui::InputTextWithHint("##LogFilter", "substring or regex...",
                                                         app.filter_buf, sizeof(app.filter_buf),
                                                         ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::Checkbox("Regex", &app.filter_regex);
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::Checkbox("Case", &app.filter_case);
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::Checkbox("Filter Only", &app.filter_only);
        ImGui::SameLine(0.0f, 6.0f);
        if (ImGui::Button(f_busy ? "Working..." : "Apply") || filt_enter) app.apply_filter();
        ImGui::SameLine(0.0f, 4.0f);
        if (ImGui::Button("Clear")) {
            app.filter_buf[0] = '\0';
            app.apply_filter();
        }

        ImGui::SameLine(0.0f, 16.0f);
        for (auto& r : app.rules) {
            ImGui::Checkbox(r.name.c_str(), &r.enabled);
            ImGui::SameLine(0.0f, 8.0f);
        }
        ImGui::NewLine();

        if (!app.filter_error.empty()) {
            ImGui::TextColored(hb::ui::err_fg(app.dark_theme), "%s", app.filter_error.c_str());
        }

        // Determine row list
        std::vector<std::size_t> filt_copy;
        {
            std::lock_guard<std::mutex> lock(app.filter_mutex);
            filt_copy = app.filtered_indices;
        }
        const bool use_filtered_view = app.filter_only && app.filter_active;
        std::vector<std::size_t> bmark_vec;
        if (app.bookmarks_only) {
            bmark_vec.assign(app.bookmarks.begin(), app.bookmarks.end());
        }
        const int total_rows = app.bookmarks_only
                                   ? static_cast<int>(bmark_vec.size())
                                   : (use_filtered_view
                                          ? static_cast<int>(filt_copy.size())
                                          : static_cast<int>(app.file.line_count()));

        const float avail_h = std::max(180.0f, ImGui::GetContentRegionAvail().y - status_h);
        const float insp_h = app.has_selection ? (app.selected_is_json ? 186.0f : 96.0f) : 0.0f;
        const float table_h = std::max(120.0f, avail_h - insp_h - (app.has_selection ? 6.0f : 0.0f));

        if (!app.file.is_open()) {
            ImGui::BeginChild("EmptyLog", ImVec2(0.0f, table_h), true);
            ImGui::TextDisabled("Drop a log file here or click 'Open Log...'. Streams multi-GB files with low RAM and zero locking.");
            ImGui::EndChild();
        } else {
            if (ImGui::BeginTable("LogTable", 3,
                                  ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                      ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                  ImVec2(0.0f, table_h))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Pin",     ImGuiTableColumnFlags_WidthFixed, 42.0f);
                ImGui::TableSetupColumn("Line",    ImGuiTableColumnFlags_WidthFixed, 72.0f);
                ImGui::TableSetupColumn("Content", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableHeadersRow();

                if (app.pending_jump_row >= 0 && app.pending_jump_row < total_rows) {
                    ImGui::SetScrollY(app.pending_jump_row * ImGui::GetTextLineHeightWithSpacing());
                    app.pending_jump_row = -1;
                }

                ImGuiListClipper clipper;
                clipper.Begin(total_rows);
                while (clipper.Step()) {
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                        const std::size_t line_idx = app.bookmarks_only
                                                         ? bmark_vec[static_cast<std::size_t>(row)]
                                                         : (use_filtered_view
                                                                ? filt_copy[static_cast<std::size_t>(row)]
                                                                : static_cast<std::size_t>(row));
                        const std::string line = app.file.read_line(line_idx, 2048);
                        const int rule_idx = hb::log::match_highlight_rule(line, app.rules);
                        const bool is_pinned = app.bookmarks.count(line_idx) > 0;
                        const bool is_sel = app.has_selection && app.selected_line == line_idx;

                        ImGui::TableNextRow();
                        ImGui::PushID(static_cast<int>(line_idx));

                        ImGui::TableSetColumnIndex(0);
                        if (hb::ui::compact_button(is_pinned ? "*" : ".")) {
                            if (is_pinned) app.bookmarks.erase(line_idx);
                            else app.bookmarks.insert(line_idx);
                        }

                        ImGui::TableSetColumnIndex(1);
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImGui::TextDisabled("%zu", line_idx + 1);
                        if (f.mono) ImGui::PopFont();

                        ImGui::TableSetColumnIndex(2);
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImVec4 col = ImGui::GetStyleColorVec4(ImGuiCol_Text);
                        if (rule_idx >= 0) col = rgba_to_vec4(app.rules[static_cast<std::size_t>(rule_idx)].rgba);
                        ImGui::PushStyleColor(ImGuiCol_Text, col);
                        if (ImGui::Selectable(line.empty() ? " " : line.c_str(), is_sel,
                                              ImGuiSelectableFlags_SpanAllColumns)) {
                            app.select_line(line_idx);
                        }
                        ImGui::PopStyleColor();
                        if (f.mono) ImGui::PopFont();
                        ImGui::PopID();
                    }
                }
                if (app.scroll_to_bottom) {
                    ImGui::SetScrollHereY(1.0f);
                    app.scroll_to_bottom = false;
                }
                ImGui::EndTable();
            }
        }

        // Collapsible Bottom Inspector
        if (app.has_selection) {
            ImGui::Spacing();
            ImGui::BeginChild("LineInspector", ImVec2(0.0f, insp_h), true);
            if (f.bold) ImGui::PushFont(f.bold);
            ImGui::Text("Line %zu Inspector%s", app.selected_line + 1,
                        app.selected_is_json ? "  [JSON Detected]" : "");
            if (f.bold) ImGui::PopFont();
            ImGui::SameLine(0.0f, 12.0f);
            if (hb::ui::compact_button("Copy Raw")) {
                ImGui::SetClipboardText(app.selected_raw.c_str());
                app.show_toast("Copied raw line.");
            }
            if (app.selected_is_json) {
                ImGui::SameLine(0.0f, 6.0f);
                if (hb::ui::compact_button("Copy JSON")) {
                    ImGui::SetClipboardText(app.selected_json.c_str());
                    app.show_toast("Copied pretty JSON.");
                }
            }
            ImGui::SameLine(0.0f, 6.0f);
            if (hb::ui::compact_button("Close")) app.has_selection = false;
            ImGui::Separator();

            if (f.mono) ImGui::PushFont(f.mono);
            if (app.selected_is_json) {
                ImGui::InputTextMultiline("##PrettyJson", app.selected_json.data(),
                                          app.selected_json.size() + 1,
                                          ImVec2(-1.0f, -1.0f),
                                          ImGuiInputTextFlags_ReadOnly);
            } else {
                ImGui::TextWrapped("%s", app.selected_raw.c_str());
            }
            if (f.mono) ImGui::PopFont();
            ImGui::EndChild();
        }

        // Status bar
        ImGui::Separator();
        if (!app.toast_msg.empty() && ImGui::GetTime() < app.toast_until) {
            ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "%s", app.toast_msg.c_str());
        } else if (app.file.is_open()) {
            ImGui::TextDisabled("%s   |   %s   |   %zu lines   |   %zu bookmarks   |   F1 Shortcuts",
                                hb::path_utf8(app.file.path().filename()).c_str(),
                                format_size(app.file.file_size()).c_str(),
                                app.file.line_count(), app.bookmarks.size());
        } else {
            ImGui::TextDisabled("No file open   |   Read-only non-locking streaming reader   |   F1 Shortcuts");
        }

        hb::ui::draw_shortcuts_modal(app.show_shortcuts, "HazardBytes Log",
                                     kLogShortcuts, std::size(kLogShortcuts));

        ImGui::End();
        ImGui::Render();

        unsigned char cr = 0, cg = 0, cb = 0;
        hb::ui::get_clear_rgb(app.dark_theme, cr, cg, cb);
        SDL_SetRenderDrawColor(renderer, cr, cg, cb, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        SDL_RenderPresent(renderer);

        ++frame_counter;
        if (!screenshot_path.empty() && frame_counter >= 6) {
            hb::ui::save_renderer_png(renderer, std::filesystem::path(screenshot_path));
            running = false;
        }
    }

    app.join_filter();
    if (screenshot_path.empty()) {
        prefs.set_bool("dark_theme", app.dark_theme);
        hb::ui::save_window(window, prefs);
        prefs.save(prefs_path);
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
