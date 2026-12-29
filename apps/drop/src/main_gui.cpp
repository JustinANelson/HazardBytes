#include "hb/drop/drop.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
#include "hb/ui/platform.hpp"
#include "hb/ui/screenshot.hpp"
#include "hb/ui/theme.hpp"
#include "hb/version.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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

void draw_qr_card(const hb::drop::QrMatrix& qr, const char* caption, bool dark) {
    if (qr.size <= 0) return;
    constexpr float kQuiet = 2.0f;
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float target_px = std::clamp(avail_w - 16.0f, 108.0f, 172.0f);
    const float cell = std::max(2.0f, std::floor(target_px / (static_cast<float>(qr.size) + kQuiet * 2.0f)));
    const float side = cell * (static_cast<float>(qr.size) + kQuiet * 2.0f);

    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(side, side));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // High-contrast light backing for reliable phone-camera scanning on dark & light themes
    dl->AddRectFilled(p, ImVec2(p.x + side, p.y + side), IM_COL32(236, 234, 228, 255), 3.0f);
    dl->AddRect(p, ImVec2(p.x + side, p.y + side),
                dark ? IM_COL32(245, 166, 35, 220) : IM_COL32(100, 96, 86, 220), 3.0f, 0, 1.5f);
    const ImU32 dark_mod = IM_COL32(18, 17, 16, 255);
    const float ox = p.x + kQuiet * cell;
    const float oy = p.y + kQuiet * cell;
    for (int y = 0; y < qr.size; ++y) {
        for (int x = 0; x < qr.size; ++x) {
            if (qr.at(x, y)) {
                dl->AddRectFilled(ImVec2(ox + x * cell, oy + y * cell),
                                  ImVec2(ox + (x + 1) * cell, oy + (y + 1) * cell),
                                  dark_mod);
            }
        }
    }
    if (caption && *caption) {
        ImGui::TextDisabled("%s", caption);
    }
}

struct PendingPick {
    std::mutex mutex;
    std::vector<std::string> paths;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* p = static_cast<PendingPick*>(userdata);
    if (!p || !filelist) return;
    {
        std::lock_guard<std::mutex> lock(p->mutex);
        p->paths.clear();
        for (int i = 0; filelist[i] != nullptr && filelist[i][0] != '\0'; ++i) {
            p->paths.emplace_back(filelist[i]);
        }
        p->has_value = !p->paths.empty();
    }
    SDL_Event ev{};
    ev.type = p->wake_event;
    SDL_PushEvent(&ev);
}

struct SendJob {
    std::atomic<bool> running{false};
    hb::drop::DropProgress progress;
    std::mutex mutex;
    bool has_done = false;
    std::string done_msg;
    std::thread worker;

    ~SendJob() {
        progress.cancel.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    }

    void start_batch(std::string host,
                     std::uint16_t port,
                     std::string pin,
                     std::vector<std::filesystem::path> paths,
                     bool encrypt) {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        progress.reset();
        {
            std::lock_guard<std::mutex> lock(mutex);
            has_done = false;
        }
        running.store(true, std::memory_order_release);
        worker = std::thread([this, host = std::move(host), port, pin = std::move(pin), paths = std::move(paths), encrypt]() {
            const auto r = hb::drop::send_batch(host, port, pin, paths, &progress, encrypt);
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (r.ok) {
                    done_msg = "Sent " + std::to_string(r.files_sent) + " file(s)" +
                               (r.files_skipped > 0 ? (", " + std::to_string(r.files_skipped) + " skipped identical") : "") +
                               " (" + hb::format_bytes(r.bytes_sent) + (encrypt ? ", AES-256-GCM" : "") + ", SHA-256 verified).";
                } else {
                    done_msg = "Send failed: " + r.error;
                }
                has_done = true;
            }
            running.store(false, std::memory_order_release);
        });
    }

    void start_clipboard_image(std::string host, std::uint16_t port, std::string pin, bool encrypt) {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        progress.reset();
        {
            std::lock_guard<std::mutex> lock(mutex);
            has_done = false;
        }
        running.store(true, std::memory_order_release);
        worker = std::thread([this, host = std::move(host), port, pin = std::move(pin), encrypt]() {
            const auto r = hb::drop::send_clipboard_image(host, port, pin, &progress, encrypt);
            {
                std::lock_guard<std::mutex> lock(mutex);
                done_msg = r.ok ? ("Beamed clipboard image (" + hb::format_bytes(r.bytes_sent) +
                                   (encrypt ? ", AES-256-GCM" : "") + ", SHA-256 verified).")
                                : ("Clipboard image failed: " + r.error);
                has_done = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

struct SavedPeer {
    std::string label;
    std::string ip;
    int port = hb::drop::kDefaultPort;
};

std::vector<SavedPeer> parse_saved_peers(std::string_view raw) {
    std::vector<SavedPeer> out;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const std::size_t semi = raw.find(';', pos);
        const std::string_view item = (semi == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, semi - pos);
        const std::size_t p1 = item.find('|');
        const std::size_t p2 = (p1 != std::string_view::npos) ? item.find('|', p1 + 1) : std::string_view::npos;
        if (p1 != std::string_view::npos && p2 != std::string_view::npos) {
            SavedPeer sp;
            sp.label = std::string(item.substr(0, p1));
            sp.ip = std::string(item.substr(p1 + 1, p2 - p1 - 1));
            try { sp.port = std::stoi(std::string(item.substr(p2 + 1))); } catch (...) {}
            if (!sp.ip.empty()) out.push_back(std::move(sp));
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return out;
}

std::string serialize_saved_peers(const std::vector<SavedPeer>& peers) {
    std::string out;
    for (std::size_t i = 0; i < peers.size(); ++i) {
        if (i > 0) out.push_back(';');
        out += peers[i].label + "|" + peers[i].ip + "|" + std::to_string(peers[i].port);
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string_view(argv[i]) == "--version") {
            std::printf("%s\n", hb::kVersion);
            return 0;
        }
    }

    const bool portable = hb::is_portable_mode(argc, argv);
    const auto prefs_path = hb::resolve_config_dir("Drop", portable) / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    bool dark = prefs.get_bool("dark_theme", true);
    int conflict_idx = std::clamp(prefs.get_int("conflict_policy", 0), 0, 2);
    bool encrypt_tx = prefs.get_bool("encrypt_tx", true);
    std::vector<SavedPeer> saved_peers = parse_saved_peers(prefs.get_string("recent_peers"));
    int listen_port = std::clamp(prefs.get_int("listen_port", hb::drop::kDefaultPort), 1024, 65535);
    const int init_w = std::clamp(prefs.get_int("win_w", 1040), 860, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 680), 580, 1600);

    std::string screenshot_path;
    bool demo_verify = false;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") demo_verify = true;
        else if (a == "--light") dark = false;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    PendingPick send_file_pick{.wake_event = wake_evt};
    PendingPick send_dir_pick{.wake_event = wake_evt};
    PendingPick save_dir_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Drop v") + hb::kVersion + (portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), init_w, init_h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 860, 580);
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
    hb::ui::apply_theme(dark, hb::ui::kAccentDrop);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    auto adapters = hb::drop::list_local_adapters();
    int adapter_idx = 0;
    char rx_pin[16] = "4821";
    bool show_qr = false;
    bool open_shortcuts = false;
    std::string qr_cached_payload;
    hb::drop::QrMatrix qr_cached_matrix;
    std::filesystem::path save_dir = portable ? (hb::get_executable_dir() / "received")
                                              : (std::filesystem::temp_directory_path() / "HazardBytesDrop");
    char tx_host[64] = "192.168.1.50";
    int tx_port = hb::drop::kDefaultPort;
    char tx_pin[16] = "4821";
    char tx_text[2048] = "Paste a link, note, or RFI snippet to beam over LAN...";

    std::snprintf(tx_host, sizeof(tx_host), "%s", adapters.front().ipv4.c_str());

    hb::drop::DropServer server;
    hb::drop::LanDiscovery discovery;
    if (const char* comp = std::getenv("COMPUTERNAME"); comp && *comp) {
        discovery.start(comp);
    } else {
        discovery.start("HazardBytes-PC");
    }
    SendJob send_job;

    std::string toast = "LAN-only transfer with QR pairing, .part resume, clipboard image beam & SHA-256.";
    if (demo_verify) {
        show_qr = true;
        toast = "Ready on " + adapters.front().ipv4 + ":" + std::to_string(listen_port) +
                " (HBD3 AES-256-GCM, QR pairing, .part resume & Ctrl+V image beam ready).";
    }

    static constexpr hb::ui::ShortcutEntry kShortcuts[] = {
        {"Ctrl+V", "Beam clipboard image (CF_DIB -> PNG)"},
        {"Drag & Drop", "Send dropped files/folders immediately"},
        {"F1", "Show keyboard shortcuts"},
    };

    bool running = true, needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 6, frame_counter = 0;

    while (running) {
        const bool send_busy = send_job.running.load(std::memory_order_acquire);
        const bool listening = server.is_running();
        SDL_Event ev;
        const bool want_poll = !screenshot_path.empty();
        const bool wait_short = send_busy || idle_frames > 0;
        const bool got_ev = want_poll ? SDL_PollEvent(&ev)
                                      : (wait_short ? SDL_WaitEventTimeout(&ev, 16)
                                                    : (listening ? SDL_WaitEventTimeout(&ev, 250) : SDL_WaitEvent(&ev)));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window))) {
                    running = false;
                } else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data && !send_busy) {
                    send_job.start_batch(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin,
                                         {fs_path_from_utf8(ev.drop.data)}, encrypt_tx);
                } else if (ev.type == SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED ||
                           ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        {
            std::lock_guard<std::mutex> lock(send_file_pick.mutex);
            if (send_file_pick.has_value) {
                std::vector<std::filesystem::path> batch;
                for (const auto& s : send_file_pick.paths) batch.push_back(fs_path_from_utf8(s));
                send_job.start_batch(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin, std::move(batch), encrypt_tx);
                send_file_pick.has_value = false;
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(send_dir_pick.mutex);
            if (send_dir_pick.has_value) {
                send_job.start_batch(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin,
                                     {fs_path_from_utf8(send_dir_pick.paths.front())}, encrypt_tx);
                send_dir_pick.has_value = false;
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(save_dir_pick.mutex);
            if (save_dir_pick.has_value) {
                save_dir = fs_path_from_utf8(save_dir_pick.paths.front());
                save_dir_pick.has_value = false;
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(send_job.mutex);
            if (send_job.has_done) {
                toast = std::move(send_job.done_msg);
                send_job.has_done = false;
                needs_redraw = true;
            }
        }

        if (send_busy) needs_redraw = true;
        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        if (ImGui::IsKeyPressed(ImGuiKey_F1)) open_shortcuts = true;
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V) && !io.WantTextInput && !send_busy) {
            send_job.start_clipboard_image(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin, encrypt_tx);
        }

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("DropRoot", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Offline LAN-Only File & Clipboard Transfer";
            hb::ui::draw_brand_header("Drop", sub.c_str(), hb::ui::kAccentDrop, portable, dark);
        }

        const float body_h = std::max(140.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 6.0f);
        if (ImGui::BeginTable("DropCols", 2, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextRow();
            // Receive Column
            ImGui::TableSetColumnIndex(0);
            ImGui::BeginChild("RxPane", ImVec2(0, body_h), true);
            ImGui::Text("Receive (LAN Server)");
            ImGui::Separator();

            ImGui::TextDisabled("Local Adapter:");
            ImGui::SetNextItemWidth(-76.0f);
            if (ImGui::BeginCombo("##adapter", adapters[adapter_idx].label.c_str())) {
                for (int i = 0; i < static_cast<int>(adapters.size()); ++i) {
                    const bool sel = (i == adapter_idx);
                    if (ImGui::Selectable(adapters[i].label.c_str(), sel)) adapter_idx = i;
                    if (sel) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::SameLine();
            if (ImGui::Button("Copy IP")) {
                ImGui::SetClipboardText(adapters[adapter_idx].ipv4.c_str());
                toast = "Copied " + adapters[adapter_idx].ipv4;
            }

            if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
            ImGui::SetNextItemWidth(148.0f);
            ImGui::InputInt("Port", &listen_port);
            listen_port = std::clamp(listen_port, 1024, 65535);
            ImGui::SetNextItemWidth(148.0f);
            ImGui::InputText("PIN (shared)", rx_pin, sizeof(rx_pin));
            if (hb::ui::fonts().mono) ImGui::PopFont();

            static constexpr const char* kConflictLabels[] = {"Skip Identical", "Auto-Rename (1)", "Overwrite"};
            ImGui::SetNextItemWidth(160.0f);
            ImGui::Combo("If exists", &conflict_idx, kConflictLabels, 3);
            if (ImGui::Button("Save Folder...")) {
                SDL_ShowOpenFolderDialog(on_picked, &save_dir_pick, window, save_dir.string().c_str(), false);
            }
            ImGui::SameLine();
            if (show_qr) {
                ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
            }
            if (ImGui::Button(show_qr ? "Hide QR" : "Show QR")) show_qr = !show_qr;
            if (show_qr) ImGui::PopStyleColor(2);
            ImGui::SameLine();
            ImGui::TextDisabled("%s", save_dir.filename().string().c_str());

            if (server.is_running()) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.24f, 0.24f, 1.0f));
                if (ImGui::Button("Stop Listening", ImVec2(-1.0f, 0))) {
                    server.stop();
                    discovery.set_announce(false, static_cast<std::uint16_t>(listen_port));
                }
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
                if (ImGui::Button("Start Listening", ImVec2(-1.0f, 0))) {
                    std::string err;
                    const auto pol = static_cast<hb::drop::ConflictPolicy>(conflict_idx);
                    const bool ok = server.start(static_cast<std::uint16_t>(listen_port), rx_pin, save_dir, &err,
                                                 pol == hb::drop::ConflictPolicy::SkipIdentical, pol);
                    discovery.set_announce(ok, static_cast<std::uint16_t>(listen_port));
                    toast = ok ? ("Listening on " + adapters[adapter_idx].ipv4 + ":" + std::to_string(listen_port))
                               : ("Server error: " + err);
                }
                ImGui::PopStyleColor(2);
            }

            if (show_qr) {
                const std::string payload = "HBDROP|" + adapters[adapter_idx].ipv4 + "|" +
                                            std::to_string(listen_port) + "|" + rx_pin;
                if (payload != qr_cached_payload) {
                    qr_cached_payload = payload;
                    qr_cached_matrix = hb::drop::generate_qr_code(payload);
                }
                ImGui::Spacing();
                draw_qr_card(qr_cached_matrix, payload.c_str(), dark);
            }

            {
                const std::uint64_t rtot = server.receive_progress().bytes_total.load();
                if (rtot > 0) {
                    const std::uint64_t rdone = server.receive_progress().bytes_done.load();
                    const float rf = std::clamp(static_cast<float>(rdone) / static_cast<float>(rtot), 0.0f, 1.0f);
                    const std::string rname = server.active_receive_name();
                    ImGui::ProgressBar(rf, ImVec2(-1.0f, 0.0f), ("Receiving " + rname).c_str());
                }
            }

            ImGui::Separator();
            ImGui::TextDisabled("Received Items");
            const auto rx = server.received_items();
            if (rx.empty()) {
                ImGui::TextDisabled("No transfers received yet.");
            } else {
                for (int i = static_cast<int>(rx.size()) - 1; i >= 0; --i) {
                    const auto& item = rx[i];
                    ImGui::PushID(i);
                    ImGui::BulletText("%s (%s)%s",
                                      item.is_file ? item.name_or_text.c_str() : "Text",
                                      hb::format_bytes(item.bytes).c_str(),
                                      item.skipped_identical ? " [skipped]" : "");
                    ImGui::SameLine();
                    if (item.is_file && ImGui::SmallButton("Reveal")) hb::ui::reveal_in_file_manager(item.saved_path);
                    else if (!item.is_file && ImGui::SmallButton("Copy")) ImGui::SetClipboardText(item.name_or_text.c_str());
                    ImGui::PopID();
                }
            }
            ImGui::EndChild();

            // Send Column
            ImGui::TableSetColumnIndex(1);
            ImGui::BeginChild("TxPane", ImVec2(0, body_h), true);
            ImGui::Text("Send to Peer");
            ImGui::Separator();
            if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
            ImGui::InputText("Target IP", tx_host, sizeof(tx_host));
            ImGui::SetNextItemWidth(148.0f);
            ImGui::InputInt("Peer Port", &tx_port);
            tx_port = std::clamp(tx_port, 1, 65535);
            ImGui::SetNextItemWidth(148.0f);
            ImGui::InputText("Peer PIN", tx_pin, sizeof(tx_pin));
            if (hb::ui::fonts().mono) ImGui::PopFont();
            ImGui::Checkbox("Encrypt (AES-256-GCM)", &encrypt_tx);
            ImGui::SameLine();
            if (ImGui::SmallButton("+ Pin Peer") && tx_host[0] != '\0') {
                bool exists = false;
                for (const auto& sp : saved_peers) if (sp.ip == tx_host && sp.port == tx_port) exists = true;
                if (!exists) {
                    saved_peers.push_back(SavedPeer{tx_host, tx_host, tx_port});
                    if (saved_peers.size() > 6) saved_peers.erase(saved_peers.begin());
                }
            }
            if (!saved_peers.empty()) {
                ImGui::TextDisabled("Saved:");
                for (std::size_t si = 0; si < saved_peers.size(); ++si) {
                    ImGui::SameLine(0.0f, 4.0f);
                    ImGui::PushID(static_cast<int>(7000 + si));
                    if (ImGui::SmallButton(saved_peers[si].label.c_str())) {
                        std::snprintf(tx_host, sizeof(tx_host), "%s", saved_peers[si].ip.c_str());
                        tx_port = saved_peers[si].port;
                    }
                    ImGui::PopID();
                }
            }

            const auto peers = discovery.peers();
            if (!peers.empty()) {
                ImGui::TextDisabled("Nearby LAN Peers:");
                for (std::size_t pi = 0; pi < peers.size() && pi < 3; ++pi) {
                    ImGui::SameLine();
                    char plbl[96];
                    std::snprintf(plbl, sizeof(plbl), "%s (%s)", peers[pi].name.c_str(), peers[pi].ip.c_str());
                    if (ImGui::SmallButton(plbl)) {
                        std::snprintf(tx_host, sizeof(tx_host), "%s", peers[pi].ip.c_str());
                        tx_port = peers[pi].port;
                    }
                }
            } else {
                ImGui::TextDisabled("Nearby LAN Peers: listening on UDP %d...", hb::drop::kDiscoveryPort);
            }

            ImGui::BeginDisabled(send_busy);
            const float half_w = (ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f;
            if (ImGui::Button("Send Files...", ImVec2(half_w, 0))) {
                SDL_ShowOpenFileDialog(on_picked, &send_file_pick, window, nullptr, 0, nullptr, true);
            }
            ImGui::SameLine(0.0f, 8.0f);
            if (ImGui::Button("Send Folder...", ImVec2(-1.0f, 0))) {
                SDL_ShowOpenFolderDialog(on_picked, &send_dir_pick, window, nullptr, false);
            }
            if (ImGui::Button("Send Image (Ctrl+V)", ImVec2(-1.0f, 0))) {
                send_job.start_clipboard_image(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin, encrypt_tx);
            }
            ImGui::EndDisabled();

            if (send_busy) {
                const std::uint64_t bd = send_job.progress.bytes_done.load();
                const std::uint64_t bt = send_job.progress.bytes_total.load();
                const double bps = send_job.progress.bytes_per_sec.load();
                const bool is_paused = send_job.progress.paused.load();
                const float frac = bt > 0 ? static_cast<float>(static_cast<double>(bd) / static_cast<double>(bt)) : 0.0f;
                const double mbs = bps / (1024.0 * 1024.0);
                const double eta = (bps > 1.0 && bt > bd) ? (static_cast<double>(bt - bd) / bps) : 0.0;
                char ptxt[128];
                if (is_paused) {
                    std::snprintf(ptxt, sizeof(ptxt), "PAUSED  %s / %s",
                                  hb::format_bytes(bd).c_str(), hb::format_bytes(bt).c_str());
                } else if (bps > 1.0) {
                    std::snprintf(ptxt, sizeof(ptxt), "%d/%d  %.1f MB/s  ETA %.0fs  (%s/%s)",
                                  send_job.progress.files_done.load(),
                                  send_job.progress.files_total.load(),
                                  mbs, eta,
                                  hb::format_bytes(bd).c_str(),
                                  hb::format_bytes(bt).c_str());
                } else {
                    std::snprintf(ptxt, sizeof(ptxt), "File %d/%d  (%s / %s)",
                                  send_job.progress.files_done.load(),
                                  send_job.progress.files_total.load(),
                                  hb::format_bytes(bd).c_str(),
                                  hb::format_bytes(bt).c_str());
                }
                ImGui::ProgressBar(frac, ImVec2(ImGui::GetContentRegionAvail().x - 144.0f, 0), ptxt);
                ImGui::SameLine();
                if (ImGui::Button(is_paused ? "Resume" : "Pause", ImVec2(64.0f, 0))) {
                    send_job.progress.paused.store(!is_paused);
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(-1.0f, 0))) send_job.progress.cancel.store(true);
            }

            ImGui::Separator();
            ImGui::TextDisabled("Send Text / Clipboard Snippet");
            const float tx_h = std::max(80.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 8.0f);
            ImGui::InputTextMultiline("##tx_text", tx_text, sizeof(tx_text), ImVec2(-1.0f, tx_h));
            if (ImGui::Button("Send Text")) {
                const auto r = hb::drop::send_text(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin, tx_text, encrypt_tx);
                toast = r.ok ? (encrypt_tx ? "Text beamed (AES-256-GCM + SHA-256)!" : "Text beamed & SHA-256 verified!")
                             : ("Send failed: " + r.error);
            }
            ImGui::SameLine();
            if (ImGui::Button("Send Clipboard")) {
                if (const char* cb = ImGui::GetClipboardText(); cb && *cb) {
                    const auto r = hb::drop::send_text(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin, cb, encrypt_tx);
                    toast = r.ok ? "Clipboard sent & verified!" : ("Send failed: " + r.error);
                } else {
                    toast = "Clipboard is empty.";
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Keys")) open_shortcuts = true;
            ImGui::EndChild();
            ImGui::EndTable();
        }

        ImGui::Separator();
        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "%s", toast.c_str());
        hb::ui::draw_shortcuts_modal(open_shortcuts, "Drop", kShortcuts, sizeof(kShortcuts) / sizeof(kShortcuts[0]));
        ImGui::End();

        ImGui::Render();
        unsigned char cr = 17, cg = 18, cb = 21;
        hb::ui::get_clear_rgb(dark, cr, cg, cb);
        SDL_SetRenderDrawColor(renderer, cr, cg, cb, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        if (!screenshot_path.empty() && ++frame_counter >= 5) {
            hb::ui::save_renderer_png(renderer, screenshot_path);
            running = false;
        }
        if (screenshot_path.empty()) SDL_RenderPresent(renderer);
    }

    if (screenshot_path.empty()) {
        int ww = 0, wh = 0;
        SDL_GetWindowSize(window, &ww, &wh);
        prefs.set_bool("dark_theme", dark);
        prefs.set_int("conflict_policy", conflict_idx);
        prefs.set_bool("encrypt_tx", encrypt_tx);
        prefs.set_string("recent_peers", serialize_saved_peers(saved_peers));
        prefs.set_int("listen_port", listen_port);
        if (ww >= 860) prefs.set_int("win_w", ww);
        if (wh >= 580) prefs.set_int("win_h", wh);
        prefs.save(prefs_path);
    }

    discovery.stop();
    server.stop();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
