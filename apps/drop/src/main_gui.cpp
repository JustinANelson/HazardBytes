#include "hb/drop/drop.hpp"
#include "hb/portable.hpp"
#include "hb/ui/platform.hpp"
#include "hb/ui/screenshot.hpp"
#include "hb/ui/theme.hpp"
#include "hb/version.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <atomic>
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
                     std::vector<std::filesystem::path> paths) {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        progress.reset();
        {
            std::lock_guard<std::mutex> lock(mutex);
            has_done = false;
        }
        running.store(true, std::memory_order_release);
        worker = std::thread([this, host = std::move(host), port, pin = std::move(pin), paths = std::move(paths)]() {
            const auto r = hb::drop::send_batch(host, port, pin, paths, &progress);
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (r.ok) {
                    done_msg = "Sent " + std::to_string(r.files_sent) + " file(s)" +
                               (r.files_skipped > 0 ? (", " + std::to_string(r.files_skipped) + " skipped identical") : "") +
                               " (" + hb::format_bytes(r.bytes_sent) + ", SHA-256 verified).";
                } else {
                    done_msg = "Send failed: " + r.error;
                }
                has_done = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

} // namespace

int main(int argc, char** argv) {
    const bool portable = hb::is_portable_mode(argc, argv);
    std::string screenshot_path;
    bool demo_verify = false;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") demo_verify = true;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    PendingPick send_file_pick{.wake_event = wake_evt};
    PendingPick send_dir_pick{.wake_event = wake_evt};
    PendingPick save_dir_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Drop v") + hb::kVersion + (portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), 1020, 650, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 860, 580);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software") : nullptr;
    if (!renderer && window) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) { SDL_Quit(); return 1; }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    bool dark = true;
    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(dark, hb::ui::kAccentDrop);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    auto adapters = hb::drop::list_local_adapters();
    int adapter_idx = 0;
    int listen_port = hb::drop::kDefaultPort;
    char rx_pin[16] = "4821";
    bool skip_existing = true;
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

    std::string toast = "Zero-account, offline LAN-only transfer with adapter picker, UDP discovery & SHA-256.";
    if (demo_verify) {
        toast = "Ready on " + adapters.front().ipv4 + ":45890 (LAN-first adapter sorting active).";
    }

    bool running = true, needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 6, frame_counter = 0;

    while (running) {
        const bool send_busy = send_job.running.load(std::memory_order_acquire);
        SDL_Event ev;
        if (screenshot_path.empty() ? SDL_WaitEventTimeout(&ev, (send_busy || idle_frames > 0) ? 16 : 250) : SDL_PollEvent(&ev)) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window))) {
                    running = false;
                } else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data && !send_busy) {
                    send_job.start_batch(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin,
                                         {fs_path_from_utf8(ev.drop.data)});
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
                send_job.start_batch(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin, std::move(batch));
                send_file_pick.has_value = false;
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(send_dir_pick.mutex);
            if (send_dir_pick.has_value) {
                send_job.start_batch(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin,
                                     {fs_path_from_utf8(send_dir_pick.paths.front())});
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
            ImGui::SetNextItemWidth(148.0f);
            ImGui::InputText("PIN (shared)", rx_pin, sizeof(rx_pin));
            if (hb::ui::fonts().mono) ImGui::PopFont();

            ImGui::Checkbox("Skip identical files (SHA-256)", &skip_existing);
            if (ImGui::Button("Save Folder...")) {
                SDL_ShowOpenFolderDialog(on_picked, &save_dir_pick, window, save_dir.string().c_str(), false);
            }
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
                    const bool ok = server.start(static_cast<std::uint16_t>(listen_port), rx_pin, save_dir, &err, skip_existing);
                    discovery.set_announce(ok, static_cast<std::uint16_t>(listen_port));
                    toast = ok ? ("Listening on " + adapters[adapter_idx].ipv4 + ":" + std::to_string(listen_port))
                               : ("Server error: " + err);
                }
                ImGui::PopStyleColor(2);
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
            ImGui::SetNextItemWidth(148.0f);
            ImGui::InputText("Peer PIN", tx_pin, sizeof(tx_pin));
            if (hb::ui::fonts().mono) ImGui::PopFont();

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
            if (ImGui::Button("Send Files...", ImVec2((ImGui::GetContentRegionAvail().x - 8.0f) * 0.5f, 0))) {
                SDL_ShowOpenFileDialog(on_picked, &send_file_pick, window, nullptr, 0, nullptr, true);
            }
            ImGui::SameLine(0.0f, 8.0f);
            if (ImGui::Button("Send Folder...", ImVec2(-1.0f, 0))) {
                SDL_ShowOpenFolderDialog(on_picked, &send_dir_pick, window, nullptr, false);
            }
            ImGui::EndDisabled();

            if (send_busy) {
                const std::uint64_t bd = send_job.progress.bytes_done.load();
                const std::uint64_t bt = send_job.progress.bytes_total.load();
                const float frac = bt > 0 ? static_cast<float>(static_cast<double>(bd) / static_cast<double>(bt)) : 0.0f;
                char ptxt[96];
                std::snprintf(ptxt, sizeof(ptxt), "File %d/%d  (%s / %s)",
                              send_job.progress.files_done.load(),
                              send_job.progress.files_total.load(),
                              hb::format_bytes(bd).c_str(),
                              hb::format_bytes(bt).c_str());
                ImGui::ProgressBar(frac, ImVec2(ImGui::GetContentRegionAvail().x - 78.0f, 0), ptxt);
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(-1.0f, 0))) send_job.progress.cancel.store(true);
            }

            ImGui::Separator();
            ImGui::TextDisabled("Send Text / Clipboard Snippet");
            const float tx_h = std::max(80.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 8.0f);
            ImGui::InputTextMultiline("##tx_text", tx_text, sizeof(tx_text), ImVec2(-1.0f, tx_h));
            if (ImGui::Button("Send Text")) {
                const auto r = hb::drop::send_text(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin, tx_text);
                toast = r.ok ? "Text beamed & SHA-256 verified!" : ("Send failed: " + r.error);
            }
            ImGui::SameLine();
            if (ImGui::Button("Send Clipboard")) {
                if (const char* cb = ImGui::GetClipboardText(); cb && *cb) {
                    const auto r = hb::drop::send_text(tx_host, static_cast<std::uint16_t>(tx_port), tx_pin, cb);
                    toast = r.ok ? "Clipboard sent & verified!" : ("Send failed: " + r.error);
                } else {
                    toast = "Clipboard is empty.";
                }
            }
            ImGui::EndChild();
            ImGui::EndTable();
        }

        ImGui::Separator();
        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "%s", toast.c_str());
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
