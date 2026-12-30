#include "hb/serial/serial.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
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
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr hb::ui::ShortcutEntry kSerialShortcuts[] = {
    {"F1",      "Toggle keyboard shortcut sheet"},
    {"Enter",   "Send command"},
    {"Up/Down", "Recall command history"},
    {"Ctrl+L",  "Clear console"},
};

constexpr int kBaudRates[] = {9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600};
constexpr const char* kBaudLabels[] = {"9600", "19200", "38400", "57600", "115200", "230400", "460800", "921600"};
constexpr const char* kFrameLabels[] = {"8N1", "8E1", "8O1", "8N2"};
constexpr const char* kEolLabels[] = {"None", "LF", "CR", "CRLF"};

struct MacroEntry {
    std::string label;
    std::string payload;
    bool is_hex = false;
};

std::string now_timestamp() {
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03lld",
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec,
                  static_cast<long long>(ms.count()));
    return buf;
}

std::string sanitize_ascii(const std::vector<std::uint8_t>& bytes) {
    std::string out;
    out.reserve(bytes.size());
    for (std::uint8_t b : bytes) {
        if (b == '\r') continue;
        if (b == '\n' || b == '\t' || (b >= 32 && b <= 126)) out.push_back(static_cast<char>(b));
        else out.push_back('.');
    }
    if (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

std::vector<MacroEntry> default_macros() {
    return {
        {"Status",        "status",                    false},
        {"Show IP",       "show ip interface brief",   false},
        {"AT Ping",       "AT",                        false},
        {"Reboot",        "reboot",                    false},
        {"Modbus Rd Reg", "01 03 00 00 00 02 C4 0B",   true},
    };
}

// ';' and '|' separate the saved macros, so inside one they are written as %3B and %7C.
std::string escape_macro(const std::string& s) {
    std::string out;
    for (const char c : s) {
        if (c == ';') out += "%3B";
        else if (c == '|') out += "%7C";
        else if (c == '%') out += "%25";
        else out.push_back(c);
    }
    return out;
}

std::string unescape_macro(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const std::string code = s.substr(i, 3);
        const char c = code == "%3B" ? ';' : code == "%7C" ? '|' : code == "%25" ? '%' : '\0';
        out.push_back(c != '\0' ? c : s[i]);
        if (c != '\0') i += 2;
    }
    return out;
}

std::string serialize_macros(const std::vector<MacroEntry>& macros) {
    std::string out;
    for (const auto& m : macros) {
        if (!out.empty()) out.push_back(';');
        out += escape_macro(m.label) + "|" + (m.is_hex ? "H" : "A") + "|" + escape_macro(m.payload);
    }
    return out.empty() ? "none" : out; // all deleted: do not bring the examples back
}

std::vector<MacroEntry> parse_macros(const std::string& raw) {
    if (raw.empty()) return default_macros();
    if (raw == "none") return {};
    std::vector<MacroEntry> out;
    std::istringstream iss(raw);
    std::string item;
    while (std::getline(iss, item, ';')) {
        const auto p1 = item.find('|');
        if (p1 == std::string::npos) continue;
        const auto p2 = item.find('|', p1 + 1);
        if (p2 == std::string::npos) continue;
        MacroEntry m;
        m.label = unescape_macro(item.substr(0, p1));
        m.is_hex = (item.substr(p1 + 1, p2 - p1 - 1) == "H");
        m.payload = unescape_macro(item.substr(p2 + 1));
        if (!m.label.empty()) out.push_back(std::move(m));
    }
    return out.empty() ? default_macros() : out;
}

struct PendingSavePick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_save_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* p = static_cast<PendingSavePick*>(userdata);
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

struct SerialApp {
    bool portable = false;
    bool demo_mode = false;
    bool dark_theme = true;
    bool show_shortcuts = false;

    std::vector<hb::serial::SerialPortInfo> ports;
    int port_idx = 0;
    int baud_idx = 4; // 115200
    int frame_idx = 0; // 8N1
    bool dtr = true;
    bool rts = false;
    bool auto_reconnect = true;
    bool want_connected = false;
    bool demo_connected = false;
    std::chrono::steady_clock::time_point last_retry = std::chrono::steady_clock::now();

    hb::serial::SerialPort serial;
    std::string connect_port; // the port in use; reconnecting must never pick another device
    int view_mode = 0; // 0=ASCII, 1=HEX, 2=Split
    bool show_timestamps = true;
    bool auto_scroll = true;
    bool scroll_bottom = false;

    std::vector<hb::serial::SerialChunk> chunks;
    std::uint64_t rx_bytes = 0;
    std::uint64_t tx_bytes = 0;

    char send_buf[512]{};
    bool send_hex = false;
    int eol_idx = 3; // CRLF
    std::vector<std::string> history;
    int history_pos = -1;
    bool refocus_input = false;

    std::vector<MacroEntry> macros;
    char new_macro_label[64]{};
    char new_macro_payload[128]{};
    bool new_macro_hex = false;

    std::string toast_msg;
    double toast_until = 0.0;

    void show_toast(std::string msg, double secs = 4.0) {
        toast_msg = std::move(msg);
        toast_until = ImGui::GetTime() + secs;
    }

    // The console shows the latest entries; the saved log has them all, up to a generous limit.
    static constexpr std::size_t kShownChunks = 2000;
    static constexpr std::size_t kMaxChunks = 400000;
    static constexpr std::size_t kMaxLogBytes = std::size_t{64} << 20;
    std::size_t log_bytes = 0;
    bool log_trimmed = false;

    void add_chunk(hb::serial::SerialChunk ch) {
        log_bytes += ch.bytes.size();
        chunks.push_back(std::move(ch));
        if (chunks.size() > kMaxChunks || log_bytes > kMaxLogBytes) {
            const auto cut = chunks.begin() + static_cast<std::ptrdiff_t>(chunks.size() / 10 + 1);
            for (auto it = chunks.begin(); it != cut; ++it) log_bytes -= it->bytes.size();
            chunks.erase(chunks.begin(), cut);
            log_trimmed = true;
        }
        if (auto_scroll) scroll_bottom = true;
    }

    void clear_log() {
        chunks.clear();
        log_bytes = 0;
        log_trimmed = false;
        rx_bytes = 0;
        tx_bytes = 0;
    }

    // Lists the ports again and keeps the chosen one chosen, wherever it is in the new list.
    void refresh_ports() {
        std::string current = connect_port;
        if (current.empty() && port_idx >= 0 && port_idx < static_cast<int>(ports.size())) {
            current = ports[static_cast<std::size_t>(port_idx)].port;
        }
        ports = hb::serial::list_serial_ports();
        port_idx = 0;
        for (std::size_t i = 0; i < ports.size(); ++i) {
            if (ports[i].port == current) port_idx = static_cast<int>(i);
        }
    }

    void push_sys(const std::string& msg, const std::string& ts = {}) {
        hb::serial::SerialChunk ch;
        ch.dir = 2;
        ch.timestamp = ts.empty() ? now_timestamp() : ts;
        ch.bytes.assign(msg.begin(), msg.end());
        add_chunk(std::move(ch));
    }

    hb::serial::SerialConfig current_cfg() const {
        hb::serial::SerialConfig c;
        if (!connect_port.empty()) {
            c.port = connect_port;
        } else if (!ports.empty() && port_idx >= 0 && port_idx < static_cast<int>(ports.size())) {
            c.port = ports[static_cast<std::size_t>(port_idx)].port;
        }
        c.baud = kBaudRates[std::clamp(baud_idx, 0, static_cast<int>(std::size(kBaudRates)) - 1)];
        c.data_bits = 8;
        c.stop_bits = (frame_idx == 3) ? 2 : 1;
        c.parity = (frame_idx == 1) ? 'E' : (frame_idx == 2) ? 'O' : 'N';
        c.dtr = dtr;
        c.rts = rts;
        return c;
    }

    bool do_connect(bool is_retry = false) {
        if (ports.empty() && connect_port.empty()) {
            if (!is_retry) show_toast("No COM ports detected.");
            return false;
        }
        const auto cfg = current_cfg();
        std::string err;
        if (!serial.open(cfg, &err)) {
            if (!is_retry) push_sys("Open failed: " + err);
            return false;
        }
        push_sys(std::string(is_retry ? "[AUTO-RECONNECTED " : "[CONNECTED ") +
                 cfg.port + " @ " + std::to_string(cfg.baud) + " " + kFrameLabels[frame_idx] + "]");
        return true;
    }

    void do_disconnect() {
        want_connected = false;
        connect_port.clear();
        if (serial.is_open()) {
            serial.close();
            push_sys("[DISCONNECTED]");
        }
    }

    // Returns false if nothing was sent, so that the typed text can stay.
    bool send_payload(std::string_view text, bool as_hex, hb::serial::EolMode eol) {
        if (text.empty() && (as_hex || eol == hb::serial::EolMode::None)) return false;
        std::vector<std::uint8_t> bytes;
        if (as_hex) {
            std::string err;
            if (!hb::serial::parse_hex_input(text, bytes, &err)) {
                show_toast(err);
                return false;
            }
        } else {
            bytes = hb::serial::apply_line_ending(text, eol);
        }

        if (!demo_mode) {
            if (!serial.is_open()) {
                show_toast("Not connected to a serial port.");
                return false;
            }
            std::string err;
            const int w = serial.write_bytes(bytes.data(), bytes.size(), &err);
            if (w < 0) {
                show_toast(err);
                return false;
            }
            if (static_cast<std::size_t>(w) < bytes.size()) { // e.g. the other side holds the line
                push_sys("[SENT ONLY " + std::to_string(w) + " OF " + std::to_string(bytes.size()) + " BYTES]");
                bytes.resize(static_cast<std::size_t>(w));
            }
        }
        tx_bytes += bytes.size();
        hb::serial::SerialChunk ch;
        ch.dir = 1;
        ch.timestamp = now_timestamp();
        ch.bytes = std::move(bytes);
        add_chunk(std::move(ch));
        return true;
    }

    void populate_demo() {
        ports = {
            {"COM4", "USB-Enhanced-SERIAL CH343 (COM4)"},
            {"COM7", "Prolific USB-to-Serial (COM7)"},
        };
        port_idx = 0;
        demo_connected = true;
        want_connected = true;
        macros = default_macros();

        auto push = [&](int dir, const char* ts, const char* txt) {
            hb::serial::SerialChunk ch;
            ch.dir = dir;
            ch.timestamp = ts;
            ch.bytes.assign(txt, txt + std::strlen(txt));
            if (dir == 0) rx_bytes += ch.bytes.size();
            if (dir == 1) tx_bytes += ch.bytes.size();
            chunks.push_back(std::move(ch));
        };
        push(2, "17:24:01.010", "[CONNECTED COM4 @ 115200 8N1]");
        push(0, "17:24:01.140", "ESP-ROM:esp32s3-20210327 | Booting HazardBytes sensor node v2.4");
        push(0, "17:24:01.390", "[wifi] Connected to LabNet (RSSI -54 dBm), IP 192.168.1.112");
        push(1, "17:24:04.012", "AT\r\n");
        push(0, "17:24:04.028", "OK");
        push(1, "17:24:07.880", "status\r\n");
        push(0, "17:24:07.912", "uptime=482s  temp=22.6C  humidity=41%  mqtt=connected");
        push(2, "17:24:12.400", "[LINK LOST] USB adapter reset detected - waiting to auto-reconnect...");
        push(2, "17:24:13.455", "[AUTO-RECONNECTED COM4 @ 115200 8N1]");
        push(0, "17:24:13.520", "ready> sensor telemetry resumed (interval=5s)");
        push(1, "17:24:15.100", "show ip interface brief\r\n");
        push(0, "17:24:15.145", "wlan0  UP  192.168.1.112/24  gw=192.168.1.1  mac=A4:CF:12:88:C1:47");
    }
};

// Up and Down in the command line. The text box owns its text while it has the focus, so the
// change has to go through it.
int recall_history(ImGuiInputTextCallbackData* data) {
    auto& app = *static_cast<SerialApp*>(data->UserData);
    const int count = static_cast<int>(app.history.size());
    if (count == 0) return 0;
    app.history_pos = std::clamp(app.history_pos + (data->EventKey == ImGuiKey_UpArrow ? 1 : -1), -1, count - 1);
    data->DeleteChars(0, data->BufTextLen);
    if (app.history_pos >= 0) data->InsertChars(0, app.history[static_cast<std::size_t>(count - 1 - app.history_pos)].c_str());
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string_view(argv[i]) == "--version") {
            std::printf("%s\n", hb::kVersion);
            return 0;
        }
    }

    SerialApp app;
    app.portable = hb::is_portable_mode(argc, argv);
    const auto prefs_path = hb::resolve_config_dir("Serial", app.portable) / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    app.dark_theme = prefs.get_bool("dark_theme", true);
    app.macros = parse_macros(prefs.get_string("macros"));
    const int init_w = std::clamp(prefs.get_int("win_w", 1180), 900, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 740), 580, 1600);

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
        app.ports = hb::serial::list_serial_ports();
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    PendingSavePick save_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Serial v") + hb::kVersion + (app.portable ? " [Portable]" : "");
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
    hb::ui::apply_theme(app.dark_theme, hb::ui::kAccentSerial);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    bool running = true;
    bool needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 8;
    int frame_counter = 0;

    while (running) {
        const bool is_live = !app.demo_mode && (app.serial.is_open() || (app.want_connected && app.auto_reconnect));
        const bool has_toast = !app.toast_msg.empty() && ImGui::GetTime() < app.toast_until;

        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : ((idle_frames > 0)
                                       ? SDL_WaitEventTimeout(&ev, 24)
                                       : ((is_live || has_toast) ? SDL_WaitEventTimeout(&ev, is_live ? 30 : 250)
                                                                 : SDL_WaitEvent(&ev)));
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
                    else if (ctrl && ev.key.key == SDLK_L) {
                        app.clear_log();
                    }
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        // Live serial read & auto-reconnect
        if (!app.demo_mode) {
            if (app.serial.is_open()) {
                static std::uint8_t buf[65536]; // one read per frame, so take all that a fast line has sent
                bool disc = false;
                const int n = app.serial.read_bytes(buf, sizeof(buf), &disc);
                if (n > 0) {
                    app.rx_bytes += static_cast<std::uint64_t>(n);
                    hb::serial::SerialChunk ch;
                    ch.dir = 0;
                    ch.timestamp = now_timestamp();
                    ch.bytes.assign(buf, buf + n);
                    app.add_chunk(std::move(ch));
                    needs_redraw = true;
                } else if (disc || n < 0) {
                    app.serial.close();
                    if (!app.auto_reconnect) {
                        app.want_connected = false;
                        app.connect_port.clear();
                    }
                    app.push_sys(app.auto_reconnect
                                     ? "[LINK LOST] Waiting to auto-reconnect..."
                                     : "[LINK LOST] Port disconnected.");
                    app.last_retry = std::chrono::steady_clock::now();
                    needs_redraw = true;
                }
            } else if (app.want_connected && app.auto_reconnect) {
                const auto now = std::chrono::steady_clock::now();
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - app.last_retry).count() >= 1000) {
                    app.last_retry = now;
                    app.refresh_ports();
                    if (app.do_connect(true)) needs_redraw = true;
                }
            }
        }

        // Save log dialog completion
        {
            std::string path;
            {
                std::lock_guard<std::mutex> lock(save_pick.mutex);
                if (save_pick.has_value) {
                    save_pick.has_value = false;
                    path = std::move(save_pick.path);
                }
            }
            if (!path.empty()) {
                const bool ok = hb::serial::export_session_log(
                    std::filesystem::path(path), app.chunks, app.view_mode == 1, app.show_timestamps);
                app.show_toast(ok ? ("Saved log: " + path) : "Failed to save log.");
                needs_redraw = true;
            }
        }

        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("HazardBytesSerialRoot", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion +
                                    "  -  Auto-Reconnecting COM / Serial Console, Hex View & Macros";
            hb::ui::draw_brand_header("Serial", sub.c_str(), hb::ui::kAccentSerial, app.portable, app.dark_theme);
        }

        const auto& f = hb::ui::fonts();
        const float status_h = ImGui::GetFrameHeight() + 8.0f;
        const bool is_connected = app.demo_mode ? app.demo_connected : app.serial.is_open();

        // Connection bar
        ImGui::BeginDisabled(!app.connect_port.empty()); // disconnect first to choose another port
        ImGui::SetNextItemWidth(250.0f);
        const std::string port_prev = !app.connect_port.empty() && !is_connected
                                          ? app.connect_port + " (waiting)"
                                      : app.ports.empty()
                                          ? std::string("No COM ports detected")
                                          : app.ports[static_cast<std::size_t>(std::clamp(app.port_idx, 0, static_cast<int>(app.ports.size()) - 1))].friendly_name;
        if (ImGui::BeginCombo("##ComPort", port_prev.c_str())) {
            for (int i = 0; i < static_cast<int>(app.ports.size()); ++i) {
                if (ImGui::Selectable(app.ports[static_cast<std::size_t>(i)].friendly_name.c_str(), i == app.port_idx)) {
                    app.port_idx = i;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine(0.0f, 4.0f);
        if (ImGui::Button("Refresh") && !app.demo_mode) app.refresh_ports();
        ImGui::EndDisabled();

        hb::ui::same_line_wrap(95.0f, 6.0f);
        ImGui::SetNextItemWidth(88.0f);
        bool line_changed = ImGui::Combo("##Baud", &app.baud_idx, kBaudLabels, static_cast<int>(std::size(kBaudLabels)));

        hb::ui::same_line_wrap(74.0f, 6.0f);
        ImGui::SetNextItemWidth(66.0f);
        line_changed |= ImGui::Combo("##Frame", &app.frame_idx, kFrameLabels, static_cast<int>(std::size(kFrameLabels)));
        if (line_changed && app.serial.is_open()) { // use the new speed right away, not at the next connect
            app.serial.close();
            app.do_connect(false);
        }

        hb::ui::same_line_wrap(135.0f, 8.0f);
        ImGui::Checkbox("Auto-Reconnect", &app.auto_reconnect);

        hb::ui::same_line_wrap(100.0f, 6.0f);
        if (!is_connected && !app.connect_port.empty()) {
            if (ImGui::Button("Stop", ImVec2(92.0f, 0.0f))) app.do_disconnect();
        } else if (!is_connected) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(hb::ui::kHazardAmber.x, hb::ui::kHazardAmber.y,
                                                          hb::ui::kHazardAmber.z, app.dark_theme ? 0.28f : 0.24f));
            if (ImGui::Button("Connect", ImVec2(92.0f, 0.0f))) {
                if (app.do_connect(false)) {
                    app.want_connected = true;
                    app.connect_port = app.current_cfg().port;
                }
            }
            ImGui::PopStyleColor();
        } else {
            if (ImGui::Button("Disconnect", ImVec2(92.0f, 0.0f))) {
                if (app.demo_mode) app.demo_connected = false;
                else app.do_disconnect();
            }
        }

        hb::ui::same_line_wrap(110.0f, 8.0f);
        const char* st_lbl = is_connected ? "CONNECTED" : (app.want_connected && app.auto_reconnect ? "RECONNECTING" : "DISCONNECTED");
        const ImVec4 st_col = is_connected ? hb::ui::ok_fg(app.dark_theme)
                                           : (app.want_connected ? hb::ui::warn_fg(app.dark_theme) : hb::ui::muted_fg(app.dark_theme));
        hb::ui::draw_badge(st_lbl, st_col, app.dark_theme);

        hb::ui::same_line_wrap(110.0f, 10.0f);
        if (ImGui::Checkbox("DTR", &app.dtr) && app.serial.is_open()) app.serial.set_dtr(app.dtr);
        ImGui::SameLine(0.0f, 6.0f);
        if (ImGui::Checkbox("RTS", &app.rts) && app.serial.is_open()) app.serial.set_rts(app.rts);

        // Display mode strip
        auto mode_btn = [&](const char* lbl, int m) {
            const bool active = (app.view_mode == m);
            if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(hb::ui::kHazardAmber.x, hb::ui::kHazardAmber.y, hb::ui::kHazardAmber.z, 0.28f));
            if (hb::ui::compact_button(lbl)) app.view_mode = m;
            if (active) ImGui::PopStyleColor();
        };
        mode_btn("ASCII", 0); ImGui::SameLine(0.0f, 4.0f);
        mode_btn("HEX", 1);   ImGui::SameLine(0.0f, 4.0f);
        mode_btn("Split", 2);
        ImGui::SameLine(0.0f, 12.0f); ImGui::Checkbox("Timestamps", &app.show_timestamps);
        ImGui::SameLine(0.0f, 10.0f); ImGui::Checkbox("Auto-Scroll", &app.auto_scroll);
        ImGui::SameLine(0.0f, 12.0f);
        if (hb::ui::compact_button("Save Log...")) {
            static const SDL_DialogFileFilter filters[] = {{"Log files", "log;txt"}};
            hb::ui::show_save_dialog(on_save_picked, &save_pick, window, filters, 1, "serial_session.log");
        }
        ImGui::SameLine(0.0f, 6.0f);
        if (hb::ui::compact_button("Clear")) {
            app.clear_log();
        }
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::TextDisabled("RX: %llu B   TX: %llu B",
                            static_cast<unsigned long long>(app.rx_bytes),
                            static_cast<unsigned long long>(app.tx_bytes));

        ImGui::Spacing();

        const float body_h = std::max(180.0f, ImGui::GetContentRegionAvail().y - status_h);
        const float macro_w = 250.0f;
        const float console_w = std::max(300.0f, ImGui::GetContentRegionAvail().x - macro_w - 8.0f);
        const float send_h = 38.0f;

        // Left: Console + Send bar
        ImGui::BeginGroup();
        ImGui::BeginChild("SerialConsole", ImVec2(console_w, body_h - send_h - 6.0f), true,
                          ImGuiWindowFlags_HorizontalScrollbar);
        if (f.mono) ImGui::PushFont(f.mono);
        const std::size_t first_shown = app.chunks.size() > SerialApp::kShownChunks ? app.chunks.size() - SerialApp::kShownChunks : 0;
        if (first_shown > 0) {
            ImGui::TextDisabled("%zu earlier entries are not shown; Save Log has them.%s", first_shown,
                                app.log_trimmed ? " The very oldest were dropped." : "");
        }
        for (std::size_t ci = first_shown; ci < app.chunks.size(); ++ci) {
            const auto& ch = app.chunks[ci];
            const ImVec4 col = (ch.dir == 1) ? hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme)
                             : (ch.dir == 2) ? hb::ui::ok_fg(app.dark_theme)
                                             : ImGui::GetStyleColorVec4(ImGuiCol_Text);
            const char* tag = (ch.dir == 1) ? "TX" : (ch.dir == 2) ? "SYS" : "RX";
            std::string prefix;
            if (app.show_timestamps) prefix += "[" + ch.timestamp + "] ";
            prefix += std::string("[") + tag + "] ";

            if (app.view_mode == 0 || ch.dir == 2) {
                ImGui::TextDisabled("%s", prefix.c_str());
                ImGui::SameLine(0.0f, 0.0f);
                ImGui::TextColored(col, "%s", sanitize_ascii(ch.bytes).c_str());
            } else if (app.view_mode == 1) {
                ImGui::TextDisabled("%s", prefix.c_str());
                ImGui::TextColored(col, "%s", hb::serial::format_hex_dump(ch.bytes.data(), ch.bytes.size()).c_str());
            } else {
                ImGui::TextDisabled("%s", prefix.c_str());
                ImGui::SameLine(0.0f, 0.0f);
                ImGui::TextColored(col, "%s", sanitize_ascii(ch.bytes).c_str());
                ImGui::TextDisabled("    %s", hb::serial::format_hex_dump(ch.bytes.data(), ch.bytes.size()).c_str());
            }
        }
        if (app.scroll_bottom) {
            ImGui::SetScrollHereY(1.0f);
            app.scroll_bottom = false;
        }
        if (f.mono) ImGui::PopFont();
        ImGui::EndChild();

        // Bottom send bar
        ImGui::BeginChild("SendBar", ImVec2(console_w, send_h), false);
        ImGui::SetNextItemWidth(console_w - 250.0f);
        if (app.refocus_input) {
            ImGui::SetKeyboardFocusHere();
            app.refocus_input = false;
        }
        const bool enter = ImGui::InputTextWithHint("##SendInput", app.send_hex ? "01 03 00 00 00 02" : "Type command...",
                                                    app.send_buf, sizeof(app.send_buf),
                                                    ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackHistory,
                                                    recall_history, &app);
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::Checkbox("HEX", &app.send_hex);
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::SetNextItemWidth(70.0f);
        ImGui::Combo("##Eol", &app.eol_idx, kEolLabels, static_cast<int>(std::size(kEolLabels)));
        ImGui::SameLine(0.0f, 6.0f);
        if (ImGui::Button("Send", ImVec2(76.0f, 0.0f)) || enter) {
            if (app.send_payload(app.send_buf, app.send_hex, static_cast<hb::serial::EolMode>(app.eol_idx))) {
                if (app.send_buf[0] != '\0') app.history.emplace_back(app.send_buf);
                app.history_pos = -1;
                app.send_buf[0] = '\0';
            }
            app.refocus_input = true;
        }
        ImGui::EndChild();
        ImGui::EndGroup();

        ImGui::SameLine(0.0f, 8.0f);

        // Right: Quick Macros panel
        ImGui::BeginChild("MacroPanel", ImVec2(macro_w, body_h), true);
        if (f.bold) ImGui::PushFont(f.bold);
        ImGui::TextUnformatted("Quick Macros");
        if (f.bold) ImGui::PopFont();
        ImGui::Separator();
        ImGui::Spacing();

        int del_idx = -1;
        for (int i = 0; i < static_cast<int>(app.macros.size()); ++i) {
            const auto& m = app.macros[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            if (ImGui::Button(m.label.c_str(), ImVec2(macro_w - 58.0f, 0.0f))) {
                app.send_payload(m.payload, m.is_hex, static_cast<hb::serial::EolMode>(app.eol_idx));
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s%s", m.is_hex ? "[HEX] " : "", m.payload.c_str());
            }
            ImGui::SameLine(0.0f, 4.0f);
            if (hb::ui::compact_button("x")) del_idx = i;
            ImGui::PopID();
        }
        auto save_macros = [&]() { // right away, not only when the app is closed
            prefs.set_string("macros", serialize_macros(app.macros));
            if (!app.demo_mode && !prefs.save(prefs_path)) app.show_toast("The macros could not be saved.");
        };
        if (del_idx >= 0) {
            app.macros.erase(app.macros.begin() + del_idx);
            save_macros();
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextDisabled("Add Macro");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##MLabel", "Label", app.new_macro_label, sizeof(app.new_macro_label));
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##MPayload", "Command or HEX", app.new_macro_payload, sizeof(app.new_macro_payload));
        ImGui::Checkbox("HEX payload", &app.new_macro_hex);
        if (ImGui::Button("+ Add Macro", ImVec2(-1.0f, 0.0f))) {
            if (app.new_macro_label[0] && app.new_macro_payload[0]) {
                app.macros.push_back({app.new_macro_label, app.new_macro_payload, app.new_macro_hex});
                save_macros();
                app.new_macro_label[0] = '\0';
                app.new_macro_payload[0] = '\0';
            }
        }
        ImGui::EndChild();

        // Status bar
        ImGui::Separator();
        if (!app.toast_msg.empty() && ImGui::GetTime() < app.toast_until) {
            ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "%s", app.toast_msg.c_str());
        } else {
            ImGui::TextDisabled("Ports detected: %zu   |   Auto-Reconnect: %s   |   Ctrl+L Clear   |   F1 Shortcuts",
                                app.ports.size(), app.auto_reconnect ? "ON" : "OFF");
        }

        hb::ui::draw_shortcuts_modal(app.show_shortcuts, "HazardBytes Serial",
                                     kSerialShortcuts, std::size(kSerialShortcuts));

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

    app.serial.close();
    if (screenshot_path.empty()) {
        prefs.set_bool("dark_theme", app.dark_theme);
        prefs.set_string("macros", serialize_macros(app.macros));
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
