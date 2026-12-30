#include "hb/deck/deck.hpp"
#include "hb/files.hpp"
#include "hb/net/net.hpp"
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
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <chrono>
#include <future>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

constexpr hb::ui::ShortcutEntry kDeckShortcuts[] = {
    {"F1",     "Toggle keyboard shortcut sheet"},
    {"F5",     "Check health of all entries"},
    {"Ctrl+N", "Add a new entry"},
    {"Esc",    "Close active modal"},
};

constexpr const char* kKinds[] = {"Host", "Service", "Project"};

void copy_buf(char* dst, std::size_t cap, std::string_view src) {
    if (cap == 0) return;
    const std::size_t n = std::min(cap - 1, src.size());
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

bool contains_ci(std::string_view hay, std::string_view needle) {
    if (needle.empty()) return true;
    if (hay.size() < needle.size()) return false;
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

std::string join_lines(const std::vector<std::string>& lines) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out += lines[i];
    }
    return out;
}

std::vector<std::string> split_lines(const char* text) {
    std::vector<std::string> out;
    std::istringstream iss(text ? text : "");
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) out.push_back(std::move(line));
    }
    return out;
}

struct PendingFilePick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_file_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* p = static_cast<PendingFilePick*>(userdata);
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

struct EditorState {
    bool open_req = false;
    bool is_new = true;
    std::string edit_id;
    char name[128]{};
    char group[64] = "Homelab";
    int kind_idx = 0;
    char host[128]{};
    int ssh_port = 22;
    char ssh_user[64]{};
    char ssh_key[256]{};
    int check_port = 0;
    char web_url[256]{};
    char smb_path[256]{};
    char folder_path[256]{};
    char custom_cmd[256]{};
    char mac[64]{};
    char notes[1024]{};
    char snippets[1024]{};

    void load_from(const hb::deck::DeckEntry& e, bool creating) {
        open_req = true;
        is_new = creating;
        edit_id = e.id;
        copy_buf(name, sizeof(name), e.name);
        copy_buf(group, sizeof(group), e.group.empty() ? "Homelab" : e.group);
        kind_idx = (e.kind == "Service") ? 1 : (e.kind == "Project") ? 2 : 0;
        copy_buf(host, sizeof(host), e.host);
        ssh_port = e.ssh_port > 0 ? e.ssh_port : 22;
        copy_buf(ssh_user, sizeof(ssh_user), e.ssh_user);
        copy_buf(ssh_key, sizeof(ssh_key), e.ssh_key);
        check_port = std::max(0, e.check_port);
        copy_buf(web_url, sizeof(web_url), e.web_url);
        copy_buf(smb_path, sizeof(smb_path), e.smb_path);
        copy_buf(folder_path, sizeof(folder_path), e.folder_path);
        copy_buf(custom_cmd, sizeof(custom_cmd), e.custom_cmd);
        copy_buf(mac, sizeof(mac), e.mac);
        copy_buf(notes, sizeof(notes), e.notes);
        copy_buf(snippets, sizeof(snippets), join_lines(e.snippets));
    }

    hb::deck::DeckEntry to_entry() const {
        hb::deck::DeckEntry e;
        e.id = is_new || edit_id.empty() ? hb::deck::make_entry_id() : edit_id;
        e.name = name;
        e.group = group[0] ? group : "General";
        e.kind = kKinds[std::clamp(kind_idx, 0, 2)];
        e.host = host;
        e.ssh_port = std::clamp(ssh_port, 1, 65535);
        e.ssh_user = ssh_user;
        e.ssh_key = ssh_key;
        e.check_port = std::clamp(check_port, 0, 65535);
        e.web_url = web_url;
        e.smb_path = smb_path;
        e.folder_path = folder_path;
        e.custom_cmd = custom_cmd;
        e.mac = mac;
        e.notes = notes;
        e.snippets = split_lines(snippets);
        return e;
    }
};

struct DeckApp {
    bool portable = false;
    bool demo_mode = false;
    bool dark_theme = true;
    bool show_shortcuts = false;
    std::filesystem::path deck_path;

    std::vector<hb::deck::DeckEntry> entries;
    bool unreadable = false;  // the list exists but could not be read, so it must not be replaced
    std::string save_problem; // stays on screen until a save works
    std::mutex health_mutex;
    std::unordered_map<std::string, hb::deck::HealthResult> health_map;
    std::atomic<bool> check_running{false};
    std::thread check_thread;
    std::vector<std::future<void>> single_checks;

    std::string selected_group = "All";
    std::string selected_id;
    char filter_buf[128]{};
    EditorState editor;

    std::string toast_msg;
    double toast_until = 0.0;
    SDL_EventType wake_event = SDL_EVENT_USER;

    void wake_ui() const {
        SDL_Event ev{};
        ev.type = wake_event;
        SDL_PushEvent(&ev);
    }

    void show_toast(std::string msg, double secs = 4.0) {
        toast_msg = std::move(msg);
        toast_until = ImGui::GetTime() + secs;
    }

    void persist() {
        if (demo_mode || deck_path.empty()) return;
        if (unreadable) {
            save_problem = "Not saved: " + hb::path_utf8(deck_path) + " could not be read when Deck started. Restart Deck.";
        } else if (!hb::deck::save_deck(deck_path, entries)) {
            save_problem = "Your changes could not be saved to " + hb::path_utf8(deck_path) + ".";
        } else {
            save_problem.clear();
        }
    }

    void start_check_all() {
        if (check_running.load() || entries.empty()) return;
        if (check_thread.joinable()) check_thread.join();
        const auto snapshot = entries;
        {
            std::lock_guard<std::mutex> lock(health_mutex);
            for (const auto& e : snapshot) {
                health_map[e.id] = {hb::deck::HealthState::Checking, -1, "Checking..."};
            }
        }
        check_running.store(true);
        check_thread = std::thread([this, snapshot]() {
            const std::size_t n_threads = std::min<std::size_t>(8, snapshot.size());
            std::atomic<std::size_t> next{0};
            std::vector<std::thread> workers;
            for (std::size_t i = 0; i < n_threads; ++i) {
                workers.emplace_back([&]() {
                    while (true) {
                        const std::size_t idx = next.fetch_add(1);
                        if (idx >= snapshot.size()) break;
                        const auto& e = snapshot[idx];
                        const auto r = hb::deck::check_entry_health(e, 600);
                        {
                            std::lock_guard<std::mutex> lock(health_mutex);
                            health_map[e.id] = r;
                        }
                        wake_ui();
                    }
                });
            }
            for (auto& w : workers) w.join();
            check_running.store(false);
            wake_ui();
        });
    }

    void start_check_one(const hb::deck::DeckEntry& e) {
        {
            std::lock_guard<std::mutex> lock(health_mutex);
            health_map[e.id] = {hb::deck::HealthState::Checking, -1, "Checking..."};
        }
        single_checks.push_back(std::async(std::launch::async, [this, e]() {
            const auto r = hb::deck::check_entry_health(e, 700);
            {
                std::lock_guard<std::mutex> lock(health_mutex);
                health_map[e.id] = r;
            }
            wake_ui();
        }));
        std::erase_if(single_checks, [](const auto& c) { return c.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
    }

    void join_threads() {
        if (check_thread.joinable()) check_thread.join();
        single_checks.clear(); // waits for them
    }

    void populate_demo() {
        entries.clear();
        auto add = [&](hb::deck::DeckEntry e, hb::deck::HealthState st, int rtt, const char* det) {
            health_map[e.id] = {st, rtt, det};
            entries.push_back(std::move(e));
        };

        add({"d1", "Proxmox Node 01", "Homelab", "Host", "192.168.1.15", 22, "root", "", 8006,
             "https://192.168.1.15:8006", "", "", "", "BC:24:11:50:7E:01",
             "Primary virtualization node running Docker, Pi-hole & lab VMs.\nNVMe mirror on ZFS.",
             {"qm list", "pct list", "zpool status"}},
            hb::deck::HealthState::Up, 2, "TCP 8006 open");

        add({"d2", "TrueNAS Vault", "Homelab", "Host", "192.168.1.10", 22, "admin", "", 445,
             "https://192.168.1.10", "\\\\192.168.1.10\\backups", "", "", "00:11:32:9A:44:2C",
             "4x8TB RAIDZ1 storage pool. Weekly snapshots retained 8 weeks.",
             {"zpool list", "df -h /mnt/vault"}},
            hb::deck::HealthState::Up, 1, "TCP 445 open");

        add({"d3", "Home Assistant", "Homelab", "Service", "192.168.1.30", 22, "root", "", 8123,
             "http://192.168.1.30:8123", "", "", "", "D8:3A:DD:44:12:09",
             "Zigbee coordinator on USB passthrough. Local MQTT broker on 1883.",
             {"ha core check", "ha core logs --lines 50"}},
            hb::deck::HealthState::Up, 3, "TCP 8123 open");

        add({"d4", "UniFi Gateway", "Networking", "Host", "192.168.1.1", 22, "root", "", 443,
             "https://192.168.1.1", "", "", "", "F0:9F:C2:31:88:10",
             "Main router & VLAN trunk gateway (LAN 1, Lab 20, IoT 30).",
             {"ip route show", "show arp"}},
            hb::deck::HealthState::Up, 1, "TCP 443 open");

        add({"d5", "Pi-hole DNS", "Networking", "Service", "192.168.1.24", 22, "pi", "", 53,
             "http://192.168.1.24/admin", "", "", "", "E4:5F:01:2B:91:F0",
             "Primary recursive DNS + local .lan records.",
             {"pihole status", "pihole -t"}},
            hb::deck::HealthState::Up, 2, "TCP 53 open");

        add({"d6", "Office Print Server", "Networking", "Service", "192.168.1.58", 22, "", "", 9100,
             "http://192.168.1.58", "", "", "", "3C:2A:F4:66:19:A2",
             "Network laser printer with static DHCP lease.",
             {}},
            hb::deck::HealthState::Down, -1, "TCP 9100 closed");

        add({"d7", "HazardBytes Suite", "Projects", "Project", "", 22, "", "", 0,
             "https://github.com/JustinANelson/HazardBytes", "", "C:\\Projects\\HazardBytes",
             "ctest --test-dir build/portable-release --output-on-failure", "",
             "Monorepo for all portable C++20 desktop utilities.",
             {"cmake --build --preset portable-release",
              "ctest --test-dir build/portable-release --output-on-failure",
              "git status -sb"}},
            hb::deck::HealthState::Local, -1, "Folder ready");

        selected_id = "d1";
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

    DeckApp app;
    app.portable = hb::is_portable_mode(argc, argv);
    const auto cfg_dir = hb::resolve_config_dir("Deck", app.portable);
    const auto prefs_path = cfg_dir / "prefs.ini";
    app.deck_path = cfg_dir / "deck.ini";

    hb::Prefs prefs;
    prefs.load(prefs_path);
    app.dark_theme = prefs.get_bool("dark_theme", true);
    const int init_w = std::clamp(prefs.get_int("win_w", 1220), 940, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 760), 580, 1600);

    std::string screenshot_path;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") app.demo_mode = true;
        else if (a == "--light") app.dark_theme = false;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
    }

    if (app.demo_mode) {
        app.populate_demo();
    } else {
        app.entries = hb::deck::load_deck(app.deck_path, &app.unreadable);
        if (app.unreadable) app.save_problem = "Your list could not be read: " + hb::path_utf8(app.deck_path) + ". Restart Deck to try again.";
        if (!app.entries.empty()) app.selected_id = app.entries[0].id;
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    app.wake_event = wake_evt;
    PendingFilePick csv_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Deck v") + hb::kVersion + (app.portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), init_w, init_h,
                                          SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 940, 580);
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
    hb::ui::apply_theme(app.dark_theme, hb::ui::kAccentDeck);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    bool running = true;
    bool needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 8;
    int frame_counter = 0;

    while (running) {
        const bool busy = app.check_running.load();
        const bool has_toast = !app.toast_msg.empty() && ImGui::GetTime() < app.toast_until;

        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : ((busy || idle_frames > 0 || has_toast)
                                       ? SDL_WaitEventTimeout(&ev, (busy || idle_frames > 0) ? 24 : 250)
                                       : SDL_WaitEvent(&ev));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT) running = false;
                else if (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                         ev.window.windowID == SDL_GetWindowID(window)) running = false;
                else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                } else if (ev.type == SDL_EVENT_KEY_DOWN) {
                    const bool ctrl = (ev.key.mod & SDL_KMOD_CTRL) != 0;
                    if (ev.key.key == SDLK_F1) app.show_shortcuts = !app.show_shortcuts;
                    else if (ev.key.key == SDLK_F5) app.start_check_all();
                    else if (ctrl && ev.key.key == SDLK_N) {
                        hb::deck::DeckEntry blank;
                        blank.group = (app.selected_group == "All") ? "Homelab" : app.selected_group;
                        app.editor.load_from(blank, true);
                    }
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        // Pending CSV import
        {
            std::string path;
            {
                std::lock_guard<std::mutex> lock(csv_pick.mutex);
                if (csv_pick.has_value) {
                    csv_pick.has_value = false;
                    path = std::move(csv_pick.path);
                }
            }
            if (!path.empty()) {
                auto imported = hb::deck::import_net_scan_csv(path);
                const std::size_t n = imported.size();
                for (auto& e : imported) app.entries.push_back(std::move(e));
                app.persist();
                app.show_toast("Imported " + std::to_string(n) + " hosts from CSV.");
                needs_redraw = true;
            }
        }

        if (busy) needs_redraw = true;
        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("HazardBytesDeckRoot", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion +
                                    "  -  Homelab & Multi-Project Launcher, Health Checks & Snippets";
            hb::ui::draw_brand_header("Deck", sub.c_str(), hb::ui::kAccentDeck, app.portable, app.dark_theme);
        }

        const auto& f = hb::ui::fonts();
        const float status_h = ImGui::GetFrameHeight() + 8.0f;

        // Top toolbar
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(hb::ui::kHazardAmber.x, hb::ui::kHazardAmber.y,
                                                      hb::ui::kHazardAmber.z, app.dark_theme ? 0.28f : 0.24f));
        if (ImGui::Button("+ Add Entry")) {
            hb::deck::DeckEntry blank;
            blank.group = (app.selected_group == "All") ? "Homelab" : app.selected_group;
            app.editor.load_from(blank, true);
        }
        ImGui::PopStyleColor();

        hb::ui::same_line_wrap(92.0f, 6.0f);
        ImGui::BeginDisabled(app.check_running.load() || app.entries.empty());
        if (ImGui::Button(app.check_running.load() ? "Checking..." : "Check All")) {
            app.start_check_all();
        }
        ImGui::EndDisabled();

        hb::ui::same_line_wrap(148.0f, 6.0f);
        if (ImGui::Button("Import ~/.ssh/config")) {
            const auto home = hb::env_path("USERPROFILE");
            if (!home.empty()) {
                const auto ssh_cfg = home / ".ssh" / "config";
                auto imported = hb::deck::import_ssh_config(ssh_cfg);
                if (imported.empty()) {
                    app.show_toast("No hosts found in " + hb::path_utf8(ssh_cfg));
                } else {
                    const std::size_t n = imported.size();
                    for (auto& e : imported) app.entries.push_back(std::move(e));
                    app.persist();
                    app.show_toast("Imported " + std::to_string(n) + " SSH hosts.");
                }
            }
        }

        hb::ui::same_line_wrap(135.0f, 6.0f);
        if (ImGui::Button("Import Net CSV...")) {
            static const SDL_DialogFileFilter filters[] = {{"CSV files", "csv"}};
            SDL_ShowOpenFileDialog(on_file_picked, &csv_pick, window, filters, 1, nullptr, false);
        }

        hb::ui::same_line_wrap(215.0f, 10.0f);
        ImGui::SetNextItemWidth(195.0f);
        ImGui::InputTextWithHint("##DeckFilter", "Filter name, host, group...",
                                 app.filter_buf, sizeof(app.filter_buf));

        ImGui::Spacing();

        // Collect group stats
        std::map<std::string, int> group_counts;
        int total_up = 0, total_down = 0;
        {
            std::lock_guard<std::mutex> lock(app.health_mutex);
            for (const auto& e : app.entries) {
                group_counts[e.group.empty() ? "General" : e.group]++;
                const auto it = app.health_map.find(e.id);
                if (it != app.health_map.end()) {
                    if (it->second.state == hb::deck::HealthState::Up) ++total_up;
                    else if (it->second.state == hb::deck::HealthState::Down) ++total_down;
                }
            }
        }

        const float body_h = std::max(180.0f, ImGui::GetContentRegionAvail().y - status_h);
        const float left_w = 180.0f;
        const float right_w = 320.0f;
        const float center_w = std::max(280.0f, ImGui::GetContentRegionAvail().x - left_w - right_w - 16.0f);

        // Left: Groups sidebar
        ImGui::BeginChild("DeckGroups", ImVec2(left_w, body_h), true);
        if (f.bold) ImGui::PushFont(f.bold);
        ImGui::TextUnformatted("Groups");
        if (f.bold) ImGui::PopFont();
        ImGui::Separator();
        ImGui::Spacing();

        auto group_row = [&](const std::string& label, int count) {
            char row_buf[128];
            std::snprintf(row_buf, sizeof(row_buf), "%s (%d)", label.c_str(), count);
            if (ImGui::Selectable(row_buf, app.selected_group == label)) {
                app.selected_group = label;
            }
        };
        group_row("All", static_cast<int>(app.entries.size()));
        for (const auto& [g, cnt] : group_counts) {
            group_row(g, cnt);
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextColored(hb::ui::ok_fg(app.dark_theme), "UP: %d", total_up);
        ImGui::TextColored(total_down > 0 ? hb::ui::err_fg(app.dark_theme) : hb::ui::muted_fg(app.dark_theme),
                           "DOWN: %d", total_down);
        ImGui::EndChild();

        ImGui::SameLine(0.0f, 8.0f);

        // Center: Entries list
        ImGui::BeginChild("DeckCenter", ImVec2(center_w, body_h), true);
        const std::string_view filt(app.filter_buf);
        const hb::deck::DeckEntry* selected_ptr = nullptr;

        if (app.entries.empty()) {
            ImGui::TextDisabled("No entries yet. Click '+ Add Entry', 'Import ~/.ssh/config', or 'Import Net CSV...'.");
        } else {
            for (const auto& e : app.entries) {
                if (app.selected_group != "All" && e.group != app.selected_group) continue;
                if (!filt.empty() && !contains_ci(e.name, filt) && !contains_ci(e.host, filt) &&
                    !contains_ci(e.group, filt) && !contains_ci(e.notes, filt)) {
                    continue;
                }
                if (e.id == app.selected_id) selected_ptr = &e;

                hb::deck::HealthResult hr;
                {
                    std::lock_guard<std::mutex> lock(app.health_mutex);
                    auto it = app.health_map.find(e.id);
                    if (it != app.health_map.end()) hr = it->second;
                }

                ImGui::PushID(e.id.c_str());
                const bool is_sel = (e.id == app.selected_id);
                const ImVec2 card_p = ImGui::GetCursorScreenPos();
                const float cw = ImGui::GetContentRegionAvail().x;
                const float ch = 74.0f;

                ImGui::PushStyleColor(ImGuiCol_ChildBg,
                                      is_sel ? (app.dark_theme ? ImVec4(0.16f, 0.17f, 0.20f, 1.0f)
                                                               : ImVec4(0.90f, 0.87f, 0.81f, 1.0f))
                                             : ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 8.0f));
                ImGui::BeginChild("RowCard", ImVec2(cw, ch), true,
                                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

                if (ImGui::IsWindowHovered() && ImGui::IsMouseClicked(0) && !ImGui::IsAnyItemHovered()) {
                    app.selected_id = e.id;
                    selected_ptr = &e;
                }

                // Row 1: Title + Kind + Right status pill
                if (f.bold) ImGui::PushFont(f.bold);
                if (ImGui::Selectable(e.name.c_str(), is_sel, ImGuiSelectableFlags_None, ImVec2(210.0f, 0.0f))) {
                    app.selected_id = e.id;
                    selected_ptr = &e;
                }
                if (f.bold) ImGui::PopFont();
                ImGui::SameLine(0.0f, 8.0f);
                ImGui::TextDisabled("[%s]", e.kind.c_str());

                char st_buf[40] = "IDLE";
                ImVec4 st_col = hb::ui::muted_fg(app.dark_theme);
                if (hr.state == hb::deck::HealthState::Up) {
                    if (hr.rtt_ms >= 0) std::snprintf(st_buf, sizeof(st_buf), "UP %dms", hr.rtt_ms);
                    else std::snprintf(st_buf, sizeof(st_buf), "UP");
                    st_col = hb::ui::ok_fg(app.dark_theme);
                } else if (hr.state == hb::deck::HealthState::Down) {
                    std::snprintf(st_buf, sizeof(st_buf), "DOWN");
                    st_col = hb::ui::err_fg(app.dark_theme);
                } else if (hr.state == hb::deck::HealthState::Local) {
                    std::snprintf(st_buf, sizeof(st_buf), "LOCAL");
                    st_col = hb::ui::kHazardAmber;
                } else if (hr.state == hb::deck::HealthState::Checking) {
                    std::snprintf(st_buf, sizeof(st_buf), "CHECK...");
                    st_col = hb::ui::warn_fg(app.dark_theme);
                }
                const float bx = ImGui::GetWindowContentRegionMax().x - (ImGui::CalcTextSize(st_buf).x + 16.0f);
                if (bx > ImGui::GetCursorPosX()) ImGui::SameLine(bx);
                else ImGui::SameLine();
                hb::ui::draw_badge(st_buf, st_col, app.dark_theme);

                // Row 2: Host / folder target (clipped cleanly before buttons) + quick launch buttons
                if (f.mono) ImGui::PushFont(f.mono);
                const std::string target_txt = !e.host.empty() ? e.host : e.folder_path;
                const std::string display_target = (target_txt.size() > 26)
                    ? ("..." + target_txt.substr(target_txt.size() - 23))
                    : target_txt;
                ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme),
                                   "%s", display_target.empty() ? "-" : display_target.c_str());
                if (f.mono) ImGui::PopFont();
                if (!target_txt.empty() && target_txt != display_target && ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", target_txt.c_str());
                }

                ImGui::SameLine(250.0f);
                auto launch_btn = [&](const char* lbl, auto fn) {
                    if (hb::ui::compact_button(lbl)) {
                        app.selected_id = e.id;
                        std::string err;
                        if (!fn(&err)) app.show_toast(err.empty() ? "Launch failed." : err);
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                };
                if (!e.host.empty()) {
                    launch_btn("SSH", [&](std::string* er) { return hb::deck::launch_ssh(e, er); });
                    launch_btn("RDP", [&](std::string* er) { return hb::deck::launch_rdp(e, er); });
                }
                if (!e.web_url.empty()) {
                    launch_btn("Web", [&](std::string* er) { return hb::deck::launch_url_or_path(e.web_url, er); });
                }
                if (!e.smb_path.empty()) {
                    launch_btn("SMB", [&](std::string* er) { return hb::deck::launch_url_or_path(e.smb_path, er); });
                }
                if (!e.folder_path.empty()) {
                    launch_btn("Folder", [&](std::string* er) { return hb::deck::launch_url_or_path(e.folder_path, er); });
                    launch_btn("Term", [&](std::string* er) { return hb::deck::launch_terminal_in_folder(e.folder_path, er); });
                }
                if (!e.mac.empty()) {
                    if (hb::ui::compact_button("WoL")) {
                        std::string err;
                        const bool ok = hb::net::send_wake_on_lan(e.mac, "255.255.255.255", 9, &err);
                        app.show_toast(ok ? ("Sent WoL magic packet to " + e.mac) : err);
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                }
                if (hb::ui::compact_button("Check")) app.start_check_one(e);

                ImGui::EndChild();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                if (is_sel) {
                    hb::ui::draw_card_accent_bar(card_p, ImVec2(card_p.x + cw, card_p.y + ch), hb::ui::kHazardAmber, 3.0f);
                }
                ImGui::Spacing();
                ImGui::PopID();
            }
        }
        ImGui::EndChild();

        ImGui::SameLine(0.0f, 8.0f);

        // Right: Selected entry inspector
        ImGui::BeginChild("DeckInspector", ImVec2(right_w, body_h), true);
        if (f.bold) ImGui::PushFont(f.bold);
        ImGui::TextUnformatted("Inspector");
        if (f.bold) ImGui::PopFont();
        ImGui::Separator();
        ImGui::Spacing();

        if (!selected_ptr && !app.entries.empty()) {
            for (const auto& e : app.entries) {
                if (e.id == app.selected_id) { selected_ptr = &e; break; }
            }
        }

        if (!selected_ptr) {
            ImGui::TextDisabled("Select an entry to inspect details, notes, and command snippets.");
        } else {
            const auto& e = *selected_ptr;
            if (f.bold) ImGui::PushFont(f.bold);
            ImGui::TextUnformatted(e.name.c_str());
            if (f.bold) ImGui::PopFont();
            ImGui::TextDisabled("%s  -  %s", e.group.c_str(), e.kind.c_str());
            ImGui::Spacing();

            if (!e.host.empty()) {
                ImGui::TextDisabled("Host:");
                ImGui::SameLine();
                if (f.mono) ImGui::PushFont(f.mono);
                ImGui::TextUnformatted(e.host.c_str());
                if (f.mono) ImGui::PopFont();
            }
            if (!e.mac.empty()) {
                const std::string vendor = hb::net::lookup_mac_vendor(e.mac);
                ImGui::TextDisabled("MAC:");
                ImGui::SameLine();
                if (f.mono) ImGui::PushFont(f.mono);
                ImGui::Text("%s%s%s", e.mac.c_str(), vendor.empty() ? "" : " ", vendor.empty() ? "" : "");
                if (f.mono) ImGui::PopFont();
                if (!vendor.empty()) ImGui::TextDisabled("Vendor: %s", vendor.c_str());
            }
            if (!e.web_url.empty()) ImGui::TextWrapped("Web: %s", e.web_url.c_str());
            if (!e.smb_path.empty()) ImGui::TextWrapped("SMB: %s", e.smb_path.c_str());
            if (!e.folder_path.empty()) ImGui::TextWrapped("Folder: %s", e.folder_path.c_str());
            if (!e.custom_cmd.empty()) {
                ImGui::Spacing();
                if (hb::ui::compact_button("Run Custom Command")) {
                    std::string err;
                    if (!hb::deck::launch_custom_command(e.custom_cmd, e.folder_path, &err)) {
                        app.show_toast(err);
                    }
                }
            }

            if (!e.notes.empty()) {
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextDisabled("Notes");
                ImGui::TextWrapped("%s", e.notes.c_str());
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextDisabled("Command Snippets");
            if (e.snippets.empty()) {
                ImGui::TextDisabled("No snippets saved for this entry.");
            } else {
                for (std::size_t si = 0; si < e.snippets.size(); ++si) {
                    ImGui::PushID(static_cast<int>(si));
                    if (hb::ui::compact_button("Copy")) {
                        ImGui::SetClipboardText(e.snippets[si].c_str());
                        app.show_toast("Copied snippet.");
                    }
                    ImGui::SameLine(0.0f, 6.0f);
                    if (f.mono) ImGui::PushFont(f.mono);
                    ImGui::TextWrapped("%s", e.snippets[si].c_str());
                    if (f.mono) ImGui::PopFont();
                    ImGui::PopID();
                }
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            if (ImGui::Button("Edit...", ImVec2(100.0f, 0.0f))) {
                app.editor.load_from(e, false);
            }
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68f, 0.22f, 0.20f, 0.90f));
            if (ImGui::Button("Delete", ImVec2(90.0f, 0.0f))) {
                const std::string del_id = e.id;
                app.entries.erase(std::remove_if(app.entries.begin(), app.entries.end(),
                                                 [&](const auto& x) { return x.id == del_id; }),
                                  app.entries.end());
                app.selected_id = app.entries.empty() ? "" : app.entries[0].id;
                app.persist();
                app.show_toast("Entry deleted.");
            }
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();

        // Add / Edit modal
        if (app.editor.open_req) {
            ImGui::OpenPopup("DeckEntryModal");
            app.editor.open_req = false;
        }
        if (ImGui::BeginPopupModal("DeckEntryModal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::SetNextItemWidth(320.0f); ImGui::InputText("Name", app.editor.name, sizeof(app.editor.name));
            ImGui::SetNextItemWidth(180.0f); ImGui::InputText("Group", app.editor.group, sizeof(app.editor.group));
            ImGui::SameLine(); ImGui::SetNextItemWidth(110.0f);
            ImGui::Combo("Kind", &app.editor.kind_idx, kKinds, 3);
            ImGui::SetNextItemWidth(220.0f); ImGui::InputText("Host / IP", app.editor.host, sizeof(app.editor.host));
            ImGui::SameLine(); ImGui::SetNextItemWidth(80.0f);
            ImGui::InputInt("Check Port", &app.editor.check_port, 0, 0);
            ImGui::SetNextItemWidth(130.0f); ImGui::InputText("SSH User", app.editor.ssh_user, sizeof(app.editor.ssh_user));
            ImGui::SameLine(); ImGui::SetNextItemWidth(80.0f);
            ImGui::InputInt("SSH Port", &app.editor.ssh_port, 0, 0);
            ImGui::SetNextItemWidth(320.0f); ImGui::InputText("SSH Key", app.editor.ssh_key, sizeof(app.editor.ssh_key));
            ImGui::SetNextItemWidth(320.0f); ImGui::InputText("Web URL", app.editor.web_url, sizeof(app.editor.web_url));
            ImGui::SetNextItemWidth(320.0f); ImGui::InputText("SMB Path", app.editor.smb_path, sizeof(app.editor.smb_path));
            ImGui::SetNextItemWidth(320.0f); ImGui::InputText("Folder Path", app.editor.folder_path, sizeof(app.editor.folder_path));
            ImGui::SetNextItemWidth(320.0f); ImGui::InputText("Custom Cmd", app.editor.custom_cmd, sizeof(app.editor.custom_cmd));
            ImGui::SetNextItemWidth(220.0f); ImGui::InputText("MAC (WoL)", app.editor.mac, sizeof(app.editor.mac));
            ImGui::InputTextMultiline("Notes", app.editor.notes, sizeof(app.editor.notes), ImVec2(360.0f, 64.0f));
            ImGui::InputTextMultiline("Snippets (1/line)", app.editor.snippets, sizeof(app.editor.snippets), ImVec2(360.0f, 70.0f));
            ImGui::Spacing();
            if (ImGui::Button("Save", ImVec2(110.0f, 0.0f))) {
                auto entry = app.editor.to_entry();
                if (!entry.name.empty()) {
                    if (app.editor.is_new) {
                        app.entries.push_back(entry);
                    } else {
                        for (auto& existing : app.entries) {
                            if (existing.id == entry.id) { existing = entry; break; }
                        }
                    }
                    app.selected_id = entry.id;
                    app.persist();
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        // Bottom status bar
        ImGui::Separator();
        if (!app.save_problem.empty()) {
            ImGui::TextColored(hb::ui::err_fg(app.dark_theme), "%s", app.save_problem.c_str());
        } else if (!app.toast_msg.empty() && ImGui::GetTime() < app.toast_until) {
            ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "%s", app.toast_msg.c_str());
        } else {
            ImGui::TextDisabled("Entries: %zu   |   Git-friendly deck.ini   |   F5 Check All   |   Ctrl+N Add   |   F1 Shortcuts",
                                app.entries.size());
        }

        hb::ui::draw_shortcuts_modal(app.show_shortcuts, "HazardBytes Deck",
                                     kDeckShortcuts, std::size(kDeckShortcuts));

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

    app.join_threads();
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
