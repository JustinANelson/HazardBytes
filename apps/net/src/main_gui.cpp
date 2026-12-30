#include "hb/net/net.hpp"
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
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr hb::ui::ShortcutEntry kNetShortcuts[] = {
    {"F1",       "Toggle keyboard shortcut sheet"},
    {"F5",       "Run/refresh active tab"},
    {"Esc",      "Cancel active scan or probe"},
    {"Ctrl+1-5", "Switch between Net tabs"},
};

struct PortPreset {
    const char* name;
    const char* spec;
};

constexpr PortPreset kPortPresets[] = {
    {"Common Web & Remote", "21,22,23,53,80,135,139,443,445,3389,5900,8080,8443"},
    {"Dev & Database",      "22,80,443,1433,1883,3000,3306,5000,5173,5432,6379,8000,8080,8443,27017"},
    {"Network & Print",     "22,23,53,80,443,502,515,554,631,9100"},
    {"Custom",              ""},
};

constexpr int kTimeoutChoicesMs[] = {200, 400, 800, 1500};
constexpr const char* kTimeoutLabels[] = {"200 ms", "400 ms", "800 ms", "1500 ms"};
constexpr int kPingIntervalsMs[] = {1000, 2000, 5000};
constexpr const char* kPingIntervalLabels[] = {"1 s", "2 s", "5 s"};

struct PendingSavePick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    int kind = 0; // 1 = hosts csv, 2 = conns csv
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

void copy_to_buf(char* dst, std::size_t cap, std::string_view src) {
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

struct NetApp {
    bool portable = false;
    bool dark_theme = true;
    bool show_shortcuts = false;
    int active_tab = 0;       // 0=scan, 1=ports, 2=ping, 3=conns, 4=tools
    int pending_tab = -1;
    std::string toast_msg;
    double toast_until = 0.0;

    // Adapters & Subnet Scan
    std::vector<hb::net::AdapterInfo> adapters;
    int selected_adapter = 0;
    char scan_range_buf[128] = "192.168.1.0/24";
    bool scan_resolve_dns = true;
    std::atomic<bool> scan_running{false};
    std::atomic<bool> scan_cancel{false};
    std::atomic<int> scan_done{0};
    int scan_total = 0;
    std::thread scan_thread;
    std::mutex scan_mutex;
    std::vector<hb::net::HostScanResult> scan_results;
    std::string scan_error;
    bool scan_completed_once = false;

    // Port Probe
    char port_host_buf[128] = "127.0.0.1";
    int port_preset_idx = 0;
    char port_spec_buf[256]{};
    int port_timeout_idx = 1;
    bool port_open_only = true;
    std::atomic<bool> port_running{false};
    std::atomic<bool> port_cancel{false};
    std::atomic<int> port_done{0};
    int port_total = 0;
    std::thread port_thread;
    std::mutex port_mutex;
    std::vector<hb::net::PortProbeResult> port_results;
    std::string port_error;
    std::string port_problem; // from the probe itself; guarded by port_mutex
    bool port_probed = false;

    // Ping Monitor
    char ping_host_buf[128] = "1.1.1.1";
    int ping_interval_idx = 0;
    std::atomic<bool> ping_running{false};
    std::atomic<bool> ping_stop{false};
    std::thread ping_thread;
    std::mutex ping_mutex;
    std::vector<hb::net::PingSample> ping_samples; // the latest ones, for the graph and the list
    std::string ping_host;                         // the host the figures belong to
    struct PingTotals {                            // of the whole run
        int sent = 0, recv = 0, min_ms = 0, max_ms = 0, last_ms = -1, jitter_count = 0;
        double sum_ms = 0.0, jitter_sum = 0.0;
        void add(const hb::net::PingSample& s) {
            ++sent;
            if (!s.ok) return;
            min_ms = recv == 0 ? s.rtt_ms : std::min(min_ms, s.rtt_ms);
            max_ms = std::max(max_ms, s.rtt_ms);
            ++recv;
            sum_ms += s.rtt_ms;
            if (last_ms >= 0) {
                jitter_sum += std::abs(s.rtt_ms - last_ms);
                ++jitter_count;
            }
            last_ms = s.rtt_ms;
        }
    };
    PingTotals ping_totals;
    int ping_next_seq = 1;

    // Active Connections
    bool conn_listening_only = false;
    char conn_filter_buf[128]{};
    std::vector<hb::net::ActiveConnection> connections;

    // DNS & WoL
    char dns_query_buf[256] = "localhost";
    hb::net::DnsLookupResult dns_res;
    std::atomic<bool> dns_running{false};
    std::thread dns_thread;
    std::mutex dns_mutex;

    char wol_mac_buf[64]{};
    char wol_bcast_buf[64] = "255.255.255.255";
    int wol_port = 9;
    std::string wol_status;
    bool wol_ok = false;

    SDL_EventType wake_event = SDL_EVENT_USER;

    void wake_ui() const {
        SDL_Event ev{};
        ev.type = wake_event;
        SDL_PushEvent(&ev);
    }

    void show_toast(std::string msg, double duration_s = 4.0) {
        toast_msg = std::move(msg);
        toast_until = ImGui::GetTime() + duration_s;
    }

    // Cables get plugged in while the app is open; keeps the chosen adapter if it is still there.
    void refresh_adapters() {
        const std::string current = adapters.empty() ? std::string() : adapters[selected_adapter].ipv4;
        adapters = hb::net::list_adapters();
        selected_adapter = 0;
        for (int i = 0; i < static_cast<int>(adapters.size()); ++i) {
            if (adapters[i].ipv4 == current) selected_adapter = i;
        }
    }

    void join_threads() {
        scan_cancel.store(true);
        port_cancel.store(true);
        ping_stop.store(true);
        if (scan_thread.joinable()) scan_thread.join();
        if (port_thread.joinable()) port_thread.join();
        if (ping_thread.joinable()) ping_thread.join();
        if (dns_thread.joinable()) dns_thread.join();
    }

    void start_subnet_scan() {
        if (scan_running.load()) return;
        if (scan_thread.joinable()) scan_thread.join();
        std::string err;
        auto ips = hb::net::parse_cidr_or_range(scan_range_buf, 1024, &err);
        if (ips.empty()) {
            scan_error = err.empty() ? "Invalid scan range." : err;
            return;
        }
        scan_error.clear();
        {
            std::lock_guard<std::mutex> lock(scan_mutex);
            scan_results.clear();
        }
        scan_total = static_cast<int>(ips.size());
        scan_done.store(0);
        scan_cancel.store(false);
        scan_running.store(true);
        const bool resolve = scan_resolve_dns;

        scan_thread = std::thread([this, ips = std::move(ips), resolve]() {
            auto found = hb::net::scan_subnet(
                ips, resolve, 260, scan_done, scan_cancel,
                [this](const hb::net::HostScanResult& h) {
                    {
                        std::lock_guard<std::mutex> lock(scan_mutex);
                        scan_results.push_back(h);
                        std::sort(scan_results.begin(), scan_results.end(),
                                  [](const auto& a, const auto& b) { return a.ip_u32 < b.ip_u32; });
                    }
                    wake_ui();
                });
            {
                std::lock_guard<std::mutex> lock(scan_mutex);
                scan_results = std::move(found);
            }
            scan_completed_once = true;
            scan_running.store(false);
            wake_ui();
        });
    }

    void start_port_probe() {
        if (port_running.load()) return;
        if (port_thread.joinable()) port_thread.join();
        std::string err;
        auto ports = hb::net::parse_port_spec(port_spec_buf, 2048, &err);
        if (ports.empty()) {
            port_error = err.empty() ? "Invalid port spec." : err;
            return;
        }
        const std::string host = port_host_buf;
        if (host.empty()) {
            port_error = "Enter a target IP or hostname.";
            return;
        }
        port_error.clear();
        {
            std::lock_guard<std::mutex> lock(port_mutex);
            port_results.clear();
            port_problem.clear();
        }
        port_probed = true;
        port_total = static_cast<int>(ports.size());
        port_done.store(0);
        port_cancel.store(false);
        port_running.store(true);
        const int timeout_ms = kTimeoutChoicesMs[std::clamp(port_timeout_idx, 0, 3)];

        port_thread = std::thread([this, host, ports = std::move(ports), timeout_ms]() {
            std::string problem;
            auto res = hb::net::probe_ports(host, ports, timeout_ms, port_done, port_cancel, &problem);
            {
                std::lock_guard<std::mutex> lock(port_mutex);
                port_problem = std::move(problem);
                port_results = std::move(res);
            }
            port_running.store(false);
            wake_ui();
        });
    }

    void start_ping() {
        if (ping_running.load()) return;
        if (ping_thread.joinable()) ping_thread.join();
        const std::string host = ping_host_buf;
        if (host.empty()) return;
        if (host != ping_host) { // never mix the figures of two hosts
            ping_samples.clear();
            ping_totals = PingTotals();
            ping_next_seq = 1;
            ping_host = host;
        }
        ping_stop.store(false);
        ping_running.store(true);
        const int interval_ms = kPingIntervalsMs[std::clamp(ping_interval_idx, 0, 2)];

        ping_thread = std::thread([this, host, interval_ms]() {
            while (!ping_stop.load(std::memory_order_relaxed)) {
                int seq = 0;
                {
                    std::lock_guard<std::mutex> lock(ping_mutex);
                    seq = ping_next_seq++;
                }
                const auto sample = hb::net::ping_once(host, seq, std::min(interval_ms, 1200));
                {
                    std::lock_guard<std::mutex> lock(ping_mutex);
                    ping_samples.push_back(sample);
                    ping_totals.add(sample);
                    if (ping_samples.size() > 180) {
                        ping_samples.erase(ping_samples.begin());
                    }
                }
                wake_ui();
                int slept = 0;
                while (slept < interval_ms && !ping_stop.load(std::memory_order_relaxed)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    slept += 50;
                }
            }
            ping_running.store(false);
            wake_ui();
        });
    }

    void stop_ping() {
        ping_stop.store(true); // the thread ends by itself; waiting here could freeze the window
    }

    void start_dns_lookup() {
        if (dns_running.load()) return;
        if (dns_thread.joinable()) dns_thread.join();
        const std::string q = dns_query_buf;
        dns_running.store(true);
        dns_thread = std::thread([this, q]() {
            auto r = hb::net::dns_lookup(q);
            {
                std::lock_guard<std::mutex> lock(dns_mutex);
                dns_res = std::move(r);
            }
            dns_running.store(false);
            wake_ui();
        });
    }

    void populate_demo_data() {
        adapters = {
            hb::net::AdapterInfo{
                "Ethernet", "Intel(R) Ethernet Controller I225-V",
                "192.168.1.42", "192.168.1.0/24", "192.168.1.1",
                "A4:34:D9:12:4A:80", 24, true, true
            },
        };
        selected_adapter = 0;
        copy_to_buf(scan_range_buf, sizeof(scan_range_buf), "192.168.1.0/24");

        auto add_host = [&](const char* ip, const char* host, const char* mac, int rtt, const char* method) {
            hb::net::HostScanResult h;
            hb::net::parse_ipv4(ip, h.ip_u32);
            h.ip = ip;
            h.hostname = host;
            h.mac = mac;
            h.vendor = hb::net::lookup_mac_vendor(mac);
            h.rtt_ms = rtt;
            h.method = method;
            scan_results.push_back(std::move(h));
        };
        scan_results.clear();
        add_host("192.168.1.1",   "gateway.lan",       "F0:9F:C2:31:88:10", 1,  "ARP+ICMP");
        add_host("192.168.1.10",  "nas-vault.lan",     "00:11:32:9A:44:2C", 1,  "ARP+ICMP");
        add_host("192.168.1.15",  "pve-node01.lan",    "BC:24:11:50:7E:01", 2,  "ARP+ICMP");
        add_host("192.168.1.24",  "pi-dns.lan",        "E4:5F:01:2B:91:F0", 2,  "ARP+ICMP");
        add_host("192.168.1.42",  "workstation.lan",   "A4:34:D9:12:4A:80", 0,  "ARP+ICMP");
        add_host("192.168.1.58",  "office-print.lan",  "3C:2A:F4:66:19:A2", 4,  "ARP+ICMP");
        add_host("192.168.1.73",  "macbook-pro.lan",   "AC:BC:32:14:9D:3E", 7,  "ARP");
        add_host("192.168.1.89",  "field-laptop.lan",  "D4:BE:D9:7A:03:55", 5,  "ARP+ICMP");
        add_host("192.168.1.112", "esp-sensor-04.lan", "A4:CF:12:88:C1:47", 14, "ARP+ICMP");
        scan_completed_once = true;
        scan_done.store(254);
        scan_total = 254;

        copy_to_buf(port_host_buf, sizeof(port_host_buf), "192.168.1.10");
        port_results = {
            {22,   "SSH",       true,  1},
            {80,   "HTTP",      true,  2},
            {443,  "HTTPS",     true,  2},
            {445,  "SMB",       true,  1},
            {5000, "UPnP/HTTP", true,  2},
            {3389, "RDP",       false, -1},
        };

        copy_to_buf(ping_host_buf, sizeof(ping_host_buf), "192.168.1.1");
        constexpr int kDemoRtts[] = {
            1, 2, 1, 1, 3, 2, 1, 1, 4, 2,
            1, 2, -1, 1, 2, 6, 3, 2, 1, 1,
            2, 1, 3, 2, 1, 2, 1, 2
        };
        ping_samples.clear();
        for (int i = 0; i < static_cast<int>(std::size(kDemoRtts)); ++i) {
            hb::net::PingSample s;
            s.seq = i + 1;
            if (kDemoRtts[i] >= 0) {
                s.ok = true;
                s.rtt_ms = kDemoRtts[i];
                s.ttl = 64;
            } else {
                s.ok = false;
                s.error = "Request timed out";
            }
            ping_samples.push_back(std::move(s));
        }
        for (const auto& s : ping_samples) ping_totals.add(s);
        ping_next_seq = static_cast<int>(ping_samples.size()) + 1;

        connections = {
            {"TCP", "0.0.0.0",       "0.0.0.0",      "LISTEN",      "System",     445,   0,     4},
            {"TCP", "127.0.0.1",     "0.0.0.0",      "LISTEN",      "hb_net.exe", 0,     0,     0},
            {"TCP", "192.168.1.42",  "192.168.1.10", "ESTABLISHED", "explorer.exe", 54122, 445, 4820},
            {"TCP", "192.168.1.42",  "1.1.1.1",      "ESTABLISHED", "svchost.exe",  54198, 443, 1940},
            {"UDP", "0.0.0.0",       "*",            "LISTEN",      "svchost.exe",  5353,  0,   2184},
        };
        copy_to_buf(wol_mac_buf, sizeof(wol_mac_buf), "D4:BE:D9:7A:03:55");
    }
};

void draw_sparkline(const std::vector<hb::net::PingSample>& samples, bool dark_theme) {
    const float h = 196.0f;
    const ImVec2 size(std::max(240.0f, ImGui::GetContentRegionAvail().x), h);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + size.x, p0.y + size.y);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 bg_col = dark_theme ? IM_COL32(20, 21, 24, 255) : IM_COL32(238, 234, 224, 255);
    const ImU32 border_col = dark_theme ? IM_COL32(58, 61, 68, 255) : IM_COL32(198, 192, 180, 255);
    const ImU32 grid_col = dark_theme ? IM_COL32(42, 45, 52, 255) : IM_COL32(216, 210, 198, 255);
    const ImU32 text_col = dark_theme ? IM_COL32(154, 158, 166, 255) : IM_COL32(98, 94, 86, 255);
    const ImU32 line_col = IM_COL32(245, 166, 35, 255); // Hazard Amber
    const ImU32 fill_col = dark_theme ? IM_COL32(245, 166, 35, 36) : IM_COL32(217, 134, 16, 34);
    const ImU32 dot_col  = dark_theme ? IM_COL32(255, 200, 92, 255) : IM_COL32(196, 114, 10, 255);
    const ImU32 loss_col = dark_theme ? IM_COL32(235, 87, 87, 220) : IM_COL32(196, 46, 46, 220);

    dl->AddRectFilled(p0, p1, bg_col, 4.0f);
    dl->AddRect(p0, p1, border_col, 4.0f);

    const float pad_l = 48.0f;
    const float pad_r = 16.0f;
    const float pad_t = 18.0f;
    const float pad_b = 22.0f;
    const ImVec2 c0(p0.x + pad_l, p0.y + pad_t);
    const ImVec2 c1(p1.x - pad_r, p1.y - pad_b);
    const float cw = std::max(10.0f, c1.x - c0.x);
    const float ch = std::max(10.0f, c1.y - c0.y);

    int max_rtt = 10;
    for (const auto& s : samples) {
        if (s.ok && s.rtt_ms > max_rtt) max_rtt = s.rtt_ms;
    }
    max_rtt = std::max(10, static_cast<int>(std::ceil(static_cast<double>(max_rtt) * 1.25 / 5.0) * 5.0));

    for (int g = 0; g <= 4; ++g) {
        const float frac = static_cast<float>(g) / 4.0f;
        const float y = c1.y - frac * ch;
        dl->AddLine(ImVec2(c0.x, y), ImVec2(c1.x, y), grid_col, 1.0f);
        char lbl[24];
        std::snprintf(lbl, sizeof(lbl), "%d ms", static_cast<int>(std::round(frac * max_rtt)));
        dl->AddText(ImVec2(p0.x + 6.0f, y - 7.0f), text_col, lbl);
    }

    if (samples.empty()) {
        const char* empty_txt = "No ping samples yet - click Start to monitor latency";
        const ImVec2 ts = ImGui::CalcTextSize(empty_txt);
        dl->AddText(ImVec2(c0.x + (cw - ts.x) * 0.5f, c0.y + (ch - ts.y) * 0.5f), text_col, empty_txt);
    } else {
        const std::size_t n = samples.size();
        const float step_x = (n > 1) ? (cw / static_cast<float>(n - 1)) : 0.0f;

        std::vector<ImVec2> seg;
        auto flush_seg = [&]() {
            if (seg.size() >= 2) {
                for (std::size_t i = 0; i + 1 < seg.size(); ++i) {
                    const ImVec2 a = seg[i];
                    const ImVec2 b = seg[i + 1];
                    dl->AddQuadFilled(a, b, ImVec2(b.x, c1.y), ImVec2(a.x, c1.y), fill_col);
                    dl->AddLine(a, b, line_col, 2.2f);
                }
            }
            for (const auto& pt : seg) {
                dl->AddCircleFilled(pt, 3.0f, dot_col);
            }
            seg.clear();
        };

        for (std::size_t i = 0; i < n; ++i) {
            const float x = (n > 1) ? (c0.x + step_x * static_cast<float>(i)) : (c0.x + cw * 0.5f);
            const auto& s = samples[i];
            if (s.ok) {
                const float frac = std::clamp(static_cast<float>(s.rtt_ms) / static_cast<float>(max_rtt), 0.0f, 1.0f);
                const float y = c1.y - frac * ch;
                seg.emplace_back(x, y);
            } else {
                flush_seg();
                dl->AddRectFilled(ImVec2(x - 2.5f, c0.y + 4.0f), ImVec2(x + 2.5f, c1.y), loss_col, 1.0f);
            }
        }
        flush_seg();

        // Footer axis labels
        char l_first[32], l_last[32];
        std::snprintf(l_first, sizeof(l_first), "Seq #%d", samples.front().seq);
        std::snprintf(l_last, sizeof(l_last), "Seq #%d", samples.back().seq);
        dl->AddText(ImVec2(c0.x, c1.y + 4.0f), text_col, l_first);
        const ImVec2 lw = ImGui::CalcTextSize(l_last);
        dl->AddText(ImVec2(c1.x - lw.x, c1.y + 4.0f), text_col, l_last);
    }

    ImGui::InvisibleButton("PingSparklineHit", size);
    if (ImGui::IsItemHovered() && !samples.empty()) {
        const ImVec2 m = ImGui::GetIO().MousePos;
        if (m.x >= c0.x && m.x <= c1.x) {
            const std::size_t n = samples.size();
            const float rel = (n > 1) ? std::clamp((m.x - c0.x) / cw, 0.0f, 1.0f) : 0.0f;
            const std::size_t idx = (n > 1)
                                        ? std::min(n - 1, static_cast<std::size_t>(std::round(rel * static_cast<float>(n - 1))))
                                        : 0;
            const auto& s = samples[idx];
            if (s.ok) {
                ImGui::SetTooltip("Seq #%d - %d ms (TTL %d)", s.seq, s.rtt_ms, s.ttl);
            } else {
                ImGui::SetTooltip("Seq #%d - TIMEOUT (%s)", s.seq, s.error.c_str());
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string_view(argv[i]) == "--version") {
            std::printf("%s\n", hb::kVersion);
            return 0;
        }
    }

    NetApp app;
    app.portable = hb::is_portable_mode(argc, argv);
    const auto prefs_path = hb::resolve_config_dir("Net", app.portable) / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    app.dark_theme = prefs.get_bool("dark_theme", true);
    const int init_w = std::clamp(prefs.get_int("win_w", 1160), 900, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 740), 580, 1600);

    copy_to_buf(app.port_spec_buf, sizeof(app.port_spec_buf), kPortPresets[0].spec);

    bool demo_verify = false;
    std::string screenshot_path;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") demo_verify = true;
        else if (a == "--light") app.dark_theme = false;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
        else if (a == "--tab" && i + 1 < argc) {
            const std::string_view t(argv[++i]);
            if (t == "scan") app.pending_tab = 0;
            else if (t == "ports") app.pending_tab = 1;
            else if (t == "ping") app.pending_tab = 2;
            else if (t == "conns") app.pending_tab = 3;
            else if (t == "tools") app.pending_tab = 4;
        }
    }

    if (demo_verify) {
        app.populate_demo_data();
    } else {
        app.adapters = hb::net::list_adapters();
        if (!app.adapters.empty()) {
            copy_to_buf(app.scan_range_buf, sizeof(app.scan_range_buf), app.adapters[0].subnet_cidr);
            if (!app.adapters[0].gateway.empty()) {
                copy_to_buf(app.ping_host_buf, sizeof(app.ping_host_buf), app.adapters[0].gateway);
                copy_to_buf(app.port_host_buf, sizeof(app.port_host_buf), app.adapters[0].gateway);
            }
        }
        app.connections = hb::net::list_active_connections();
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    app.wake_event = wake_evt;
    PendingSavePick save_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Net v") + hb::kVersion + (app.portable ? " [Portable]" : "");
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
    hb::ui::apply_theme(app.dark_theme, hb::ui::kAccentNet);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    bool running = true;
    bool needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 8;
    int frame_counter = 0;

    while (running) {
        const bool busy = app.scan_running.load() || app.port_running.load() ||
                          app.dns_running.load(); // the ping monitor wakes the window for each reply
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
                    const auto key = ev.key.key;
                    const bool ctrl = (ev.key.mod & SDL_KMOD_CTRL) != 0;
                    if (key == SDLK_F1) app.show_shortcuts = !app.show_shortcuts;
                    else if (key == SDLK_ESCAPE) {
                        if (app.show_shortcuts) app.show_shortcuts = false;
                        else {
                            app.scan_cancel.store(true);
                            app.port_cancel.store(true);
                        }
                    } else if (key == SDLK_F5) {
                        if (app.active_tab == 0) app.start_subnet_scan();
                        else if (app.active_tab == 1) app.start_port_probe();
                        else if (app.active_tab == 2 && !app.ping_running.load()) app.start_ping();
                        else if (app.active_tab == 3) app.connections = hb::net::list_active_connections();
                        else if (app.active_tab == 4) app.start_dns_lookup();
                    } else if (ctrl && key >= SDLK_1 && key <= SDLK_5) {
                        app.pending_tab = static_cast<int>(key - SDLK_1);
                    }
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        // Pending save dialog completion
        {
            std::string path;
            int kind = 0;
            {
                std::lock_guard<std::mutex> lock(save_pick.mutex);
                if (save_pick.has_value) {
                    save_pick.has_value = false;
                    path = std::move(save_pick.path);
                    kind = save_pick.kind;
                }
            }
            if (!path.empty()) {
                bool ok = false;
                if (kind == 1) {
                    std::lock_guard<std::mutex> lock(app.scan_mutex);
                    ok = hb::net::export_hosts_csv(std::filesystem::path(path), app.scan_results);
                } else if (kind == 2) {
                    ok = hb::net::export_connections_csv(std::filesystem::path(path), app.connections);
                }
                app.show_toast(ok ? ("Exported CSV: " + path) : "Failed to write CSV file.");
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
        ImGui::Begin("HazardBytesNetRoot", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion +
                                    "  -  LAN Scanner, Port Probe, Ping Monitor & Active Connections";
            hb::ui::draw_brand_header("Net", sub.c_str(), hb::ui::kAccentNet, app.portable, app.dark_theme);
        }

        const auto& f = hb::ui::fonts();
        const float status_h = ImGui::GetFrameHeight() + 8.0f;

        if (ImGui::BeginTabBar("NetTabs")) {
            auto tab_flags = [&](int idx) -> ImGuiTabItemFlags {
                return (app.pending_tab == idx) ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
            };

            // ==================== TAB 1: SUBNET SCAN ====================
            if (ImGui::BeginTabItem("Subnet Scan", nullptr, tab_flags(0))) {
                if (app.pending_tab == 0) app.pending_tab = -1;
                app.active_tab = 0;

                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Adapter:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(260.0f);
                const std::string adapter_preview = app.adapters.empty()
                    ? std::string("No active IPv4 adapters")
                    : (app.adapters[app.selected_adapter].name + " - " + app.adapters[app.selected_adapter].ipv4 +
                       "/" + std::to_string(app.adapters[app.selected_adapter].prefix_len));
                if (ImGui::BeginCombo("##Adapter", adapter_preview.c_str())) {
                    if (ImGui::IsWindowAppearing() && !demo_verify) app.refresh_adapters();
                    for (int i = 0; i < static_cast<int>(app.adapters.size()); ++i) {
                        const auto& a = app.adapters[i];
                        const std::string label = a.name + " - " + a.ipv4 + "/" + std::to_string(a.prefix_len) +
                                                  (a.is_lan ? " [LAN]" : "");
                        if (ImGui::Selectable(label.c_str(), i == app.selected_adapter)) {
                            app.selected_adapter = i;
                            copy_to_buf(app.scan_range_buf, sizeof(app.scan_range_buf), a.subnet_cidr);
                        }
                    }
                    ImGui::EndCombo();
                }

                hb::ui::same_line_wrap(215.0f, 10.0f);
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Range:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(165.0f);
                ImGui::InputText("##ScanRange", app.scan_range_buf, sizeof(app.scan_range_buf));

                hb::ui::same_line_wrap(155.0f, 8.0f);
                ImGui::Checkbox("Resolve Hostnames", &app.scan_resolve_dns);

                const bool s_busy = app.scan_running.load();
                hb::ui::same_line_wrap(95.0f, 8.0f);
                if (!s_busy) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(hb::ui::kHazardAmber.x, hb::ui::kHazardAmber.y,
                                                                  hb::ui::kHazardAmber.z, app.dark_theme ? 0.28f : 0.24f));
                    if (ImGui::Button("Scan LAN", ImVec2(88.0f, 0.0f))) app.start_subnet_scan();
                    ImGui::PopStyleColor();
                } else {
                    if (ImGui::Button("Cancel", ImVec2(88.0f, 0.0f))) app.scan_cancel.store(true);
                }

                hb::ui::same_line_wrap(110.0f, 6.0f);
                if (ImGui::Button("Export CSV...")) {
                    save_pick.kind = 1;
                    static const SDL_DialogFileFilter filters[] = {{"CSV files", "csv"}};
                    hb::ui::show_save_dialog(on_save_picked, &save_pick, window, filters, 1, "lan_scan.csv");
                }

                // Adapter info strip / progress bar
                ImGui::Spacing();
                if (!app.adapters.empty()) {
                    const auto& ad = app.adapters[app.selected_adapter];
                    if (f.mono) ImGui::PushFont(f.mono);
                    ImGui::TextDisabled("GW: %s   MAC: %s   (%s)",
                                        ad.gateway.empty() ? "-" : ad.gateway.c_str(),
                                        ad.mac.empty() ? "-" : ad.mac.c_str(),
                                        ad.description.c_str());
                    if (f.mono) ImGui::PopFont();
                }
                if (!app.scan_error.empty()) {
                    ImGui::TextColored(hb::ui::err_fg(app.dark_theme), "%s", app.scan_error.c_str());
                } else if (s_busy && app.scan_total > 0) {
                    const int d = app.scan_done.load();
                    const float frac = std::clamp(static_cast<float>(d) / static_cast<float>(app.scan_total), 0.0f, 1.0f);
                    char pbuf[64];
                    std::snprintf(pbuf, sizeof(pbuf), "Scanning %d / %d hosts...", d, app.scan_total);
                    ImGui::ProgressBar(frac, ImVec2(320.0f, 16.0f), pbuf);
                }

                ImGui::Spacing();
                const float tbl_h = std::max(140.0f, ImGui::GetContentRegionAvail().y - status_h);
                std::vector<hb::net::HostScanResult> snapshot;
                {
                    std::lock_guard<std::mutex> lock(app.scan_mutex);
                    snapshot = app.scan_results;
                }

                if (ImGui::BeginTable("HostTable", 7,
                                      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                      ImVec2(0.0f, tbl_h))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("IP",       ImGuiTableColumnFlags_WidthFixed, 128.0f);
                    ImGui::TableSetupColumn("Hostname", ImGuiTableColumnFlags_WidthStretch, 1.3f);
                    ImGui::TableSetupColumn("MAC",      ImGuiTableColumnFlags_WidthFixed, 146.0f);
                    ImGui::TableSetupColumn("Vendor",   ImGuiTableColumnFlags_WidthStretch, 1.0f);
                    ImGui::TableSetupColumn("RTT",      ImGuiTableColumnFlags_WidthFixed, 68.0f);
                    ImGui::TableSetupColumn("Method",   ImGuiTableColumnFlags_WidthFixed, 88.0f);
                    ImGui::TableSetupColumn("Actions",  ImGuiTableColumnFlags_WidthFixed, 154.0f);
                    ImGui::TableHeadersRow();

                    for (std::size_t i = 0; i < snapshot.size(); ++i) {
                        const auto& h = snapshot[i];
                        ImGui::TableNextRow();
                        ImGui::PushID(static_cast<int>(i));

                        ImGui::TableSetColumnIndex(0);
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "%s", h.ip.c_str());
                        if (f.mono) ImGui::PopFont();

                        ImGui::TableSetColumnIndex(1);
                        if (!h.hostname.empty()) ImGui::TextUnformatted(h.hostname.c_str());
                        else ImGui::TextDisabled("-");

                        ImGui::TableSetColumnIndex(2);
                        if (f.mono) ImGui::PushFont(f.mono);
                        if (!h.mac.empty()) ImGui::TextUnformatted(h.mac.c_str());
                        else ImGui::TextDisabled("-");
                        if (f.mono) ImGui::PopFont();

                        ImGui::TableSetColumnIndex(3);
                        if (!h.vendor.empty()) ImGui::TextUnformatted(h.vendor.c_str());
                        else ImGui::TextDisabled("Unknown");

                        ImGui::TableSetColumnIndex(4);
                        if (h.rtt_ms >= 0) ImGui::Text("%d ms", h.rtt_ms);
                        else ImGui::TextDisabled("-");

                        ImGui::TableSetColumnIndex(5);
                        ImGui::TextColored(h.method == "ARP+ICMP" ? hb::ui::ok_fg(app.dark_theme)
                                                                  : hb::ui::muted_fg(app.dark_theme),
                                           "%s", h.method.c_str());

                        ImGui::TableSetColumnIndex(6);
                        if (hb::ui::compact_button("Ports")) {
                            copy_to_buf(app.port_host_buf, sizeof(app.port_host_buf), h.ip);
                            app.pending_tab = 1;
                        }
                        ImGui::SameLine(0.0f, 4.0f);
                        if (hb::ui::compact_button("Ping")) {
                            copy_to_buf(app.ping_host_buf, sizeof(app.ping_host_buf), h.ip);
                            app.pending_tab = 2;
                        }
                        ImGui::SameLine(0.0f, 4.0f);
                        ImGui::BeginDisabled(h.mac.empty());
                        if (hb::ui::compact_button("WoL")) {
                            copy_to_buf(app.wol_mac_buf, sizeof(app.wol_mac_buf), h.mac);
                            app.pending_tab = 4;
                        }
                        ImGui::EndDisabled();

                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }

            // ==================== TAB 2: PORT PROBE ====================
            if (ImGui::BeginTabItem("Port Probe", nullptr, tab_flags(1))) {
                if (app.pending_tab == 1) app.pending_tab = -1;
                app.active_tab = 1;

                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Target:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(165.0f);
                ImGui::InputText("##PortTarget", app.port_host_buf, sizeof(app.port_host_buf));

                hb::ui::same_line_wrap(215.0f, 8.0f);
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Preset:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(175.0f);
                if (ImGui::BeginCombo("##PortPreset", kPortPresets[app.port_preset_idx].name)) {
                    for (int i = 0; i < static_cast<int>(std::size(kPortPresets)); ++i) {
                        if (ImGui::Selectable(kPortPresets[i].name, i == app.port_preset_idx)) {
                            app.port_preset_idx = i;
                            if (kPortPresets[i].spec[0] != '\0') {
                                copy_to_buf(app.port_spec_buf, sizeof(app.port_spec_buf), kPortPresets[i].spec);
                            }
                        }
                    }
                    ImGui::EndCombo();
                }

                hb::ui::same_line_wrap(120.0f, 8.0f);
                ImGui::SetNextItemWidth(92.0f);
                ImGui::Combo("##PortTimeout", &app.port_timeout_idx, kTimeoutLabels,
                             static_cast<int>(std::size(kTimeoutLabels)));

                hb::ui::same_line_wrap(105.0f, 8.0f);
                ImGui::Checkbox("Open Only", &app.port_open_only);

                const bool p_busy = app.port_running.load();
                hb::ui::same_line_wrap(92.0f, 8.0f);
                if (!p_busy) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(hb::ui::kHazardAmber.x, hb::ui::kHazardAmber.y,
                                                                  hb::ui::kHazardAmber.z, app.dark_theme ? 0.28f : 0.24f));
                    if (ImGui::Button("Probe", ImVec2(82.0f, 0.0f))) app.start_port_probe();
                    ImGui::PopStyleColor();
                } else {
                    if (ImGui::Button("Cancel", ImVec2(82.0f, 0.0f))) app.port_cancel.store(true);
                }

                ImGui::Spacing();
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Ports:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(-1.0f);
                if (ImGui::InputText("##PortSpec", app.port_spec_buf, sizeof(app.port_spec_buf))) {
                    app.port_preset_idx = 3; // Custom
                }

                if (!app.port_error.empty()) {
                    ImGui::TextColored(hb::ui::err_fg(app.dark_theme), "%s", app.port_error.c_str());
                } else if (p_busy && app.port_total > 0) {
                    const int d = app.port_done.load();
                    const float frac = std::clamp(static_cast<float>(d) / static_cast<float>(app.port_total), 0.0f, 1.0f);
                    char pbuf[64];
                    std::snprintf(pbuf, sizeof(pbuf), "Probing %d / %d ports...", d, app.port_total);
                    ImGui::ProgressBar(frac, ImVec2(320.0f, 16.0f), pbuf);
                }

                ImGui::Spacing();
                std::vector<hb::net::PortProbeResult> snapshot;
                std::string problem;
                {
                    std::lock_guard<std::mutex> lock(app.port_mutex);
                    snapshot = app.port_results;
                    problem = app.port_problem;
                }
                const bool udp = std::any_of(snapshot.begin(), snapshot.end(),
                                             [](const auto& r) { return hb::net::is_udp_service(r.port); });
                if (!problem.empty()) {
                    ImGui::TextColored(hb::ui::err_fg(app.dark_theme), "%s", problem.c_str());
                } else if (!p_busy && app.port_probed && app.port_error.empty()) {
                    const auto open = std::count_if(snapshot.begin(), snapshot.end(), [](const auto& r) { return r.open; });
                    ImGui::TextDisabled("%d of %d ports open.%s", static_cast<int>(open), static_cast<int>(snapshot.size()),
                                        udp ? " Only TCP is checked: BACnet, SNMP, DHCP and NTP use UDP." : "");
                }
                const float tbl_h = std::max(140.0f, ImGui::GetContentRegionAvail().y - status_h);

                if (ImGui::BeginTable("PortTable", 4,
                                      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                      ImVec2(0.0f, tbl_h))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Port",    ImGuiTableColumnFlags_WidthFixed, 96.0f);
                    ImGui::TableSetupColumn("Service", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                    ImGui::TableSetupColumn("State",   ImGuiTableColumnFlags_WidthFixed, 108.0f);
                    ImGui::TableSetupColumn("RTT",     ImGuiTableColumnFlags_WidthFixed, 88.0f);
                    ImGui::TableHeadersRow();

                    for (const auto& pr : snapshot) {
                        if (app.port_open_only && !pr.open) continue;
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImGui::Text("%u", pr.port);
                        if (f.mono) ImGui::PopFont();

                        ImGui::TableSetColumnIndex(1);
                        if (!pr.service.empty()) ImGui::TextUnformatted(pr.service.c_str());
                        else ImGui::TextDisabled("-");

                        ImGui::TableSetColumnIndex(2);
                        hb::ui::draw_badge(pr.open ? "OPEN" : hb::net::is_udp_service(pr.port) ? "UDP ONLY" : "CLOSED",
                                           pr.open ? hb::ui::ok_fg(app.dark_theme) : hb::ui::muted_fg(app.dark_theme),
                                           app.dark_theme);

                        ImGui::TableSetColumnIndex(3);
                        if (pr.open && pr.rtt_ms >= 0) ImGui::Text("%d ms", pr.rtt_ms);
                        else ImGui::TextDisabled("-");
                    }
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }

            // ==================== TAB 3: PING MONITOR ====================
            if (ImGui::BeginTabItem("Ping Monitor", nullptr, tab_flags(2))) {
                if (app.pending_tab == 2) app.pending_tab = -1;
                app.active_tab = 2;

                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Target:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(190.0f);
                ImGui::InputText("##PingTarget", app.ping_host_buf, sizeof(app.ping_host_buf));

                hb::ui::same_line_wrap(145.0f, 8.0f);
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Interval:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(82.0f);
                ImGui::Combo("##PingInterval", &app.ping_interval_idx, kPingIntervalLabels,
                             static_cast<int>(std::size(kPingIntervalLabels)));

                const bool pg_busy = app.ping_running.load();
                hb::ui::same_line_wrap(92.0f, 8.0f);
                if (!pg_busy) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(hb::ui::kHazardAmber.x, hb::ui::kHazardAmber.y,
                                                                  hb::ui::kHazardAmber.z, app.dark_theme ? 0.28f : 0.24f));
                    if (ImGui::Button("Start", ImVec2(82.0f, 0.0f))) app.start_ping();
                    ImGui::PopStyleColor();
                } else {
                    const bool stopping = app.ping_stop.load();
                    ImGui::BeginDisabled(stopping);
                    if (ImGui::Button(stopping ? "Stopping" : "Stop", ImVec2(82.0f, 0.0f))) app.stop_ping();
                    ImGui::EndDisabled();
                }

                hb::ui::same_line_wrap(74.0f, 6.0f);
                if (ImGui::Button("Clear")) {
                    std::lock_guard<std::mutex> lock(app.ping_mutex);
                    app.ping_samples.clear();
                    app.ping_totals = NetApp::PingTotals();
                    app.ping_next_seq = 1;
                }

                std::vector<hb::net::PingSample> samples;
                NetApp::PingTotals totals;
                {
                    std::lock_guard<std::mutex> lock(app.ping_mutex);
                    samples = app.ping_samples;
                    totals = app.ping_totals;
                }

                const int sent = totals.sent, recv = totals.recv, min_r = totals.min_ms, max_r = totals.max_ms;
                const int jitter_cnt = totals.jitter_count;
                const double loss_pct = (sent > 0) ? (100.0 * (sent - recv) / static_cast<double>(sent)) : 0.0;
                const double avg_r = (recv > 0) ? (totals.sum_ms / static_cast<double>(recv)) : 0.0;
                const double jitter = (jitter_cnt > 0) ? (totals.jitter_sum / static_cast<double>(jitter_cnt)) : 0.0;

                ImGui::Spacing();
                if (ImGui::BeginTable("PingKpis", 7, ImGuiTableFlags_SizingStretchSame)) {
                    auto kpi = [&](int col, const char* label, const char* val, ImVec4 vc) {
                        ImGui::TableSetColumnIndex(col);
                        ImGui::BeginChild(label, ImVec2(0.0f, 54.0f), true,
                                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                        ImGui::TextDisabled("%s", label);
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImGui::TextColored(vc, "%s", val);
                        if (f.mono) ImGui::PopFont();
                        ImGui::EndChild();
                    };
                    char b1[24], b2[24], b3[24], b4[24], b5[24], b6[24], b7[24];
                    std::snprintf(b1, sizeof(b1), "%d", sent);
                    std::snprintf(b2, sizeof(b2), "%d", recv);
                    std::snprintf(b3, sizeof(b3), "%.1f%%", loss_pct);
                    std::snprintf(b4, sizeof(b4), recv ? "%d ms" : "-", recv ? min_r : 0);
                    std::snprintf(b5, sizeof(b5), recv ? "%.1f ms" : "-", avg_r);
                    std::snprintf(b6, sizeof(b6), recv ? "%d ms" : "-", recv ? max_r : 0);
                    std::snprintf(b7, sizeof(b7), jitter_cnt ? "%.1f ms" : "-", jitter);

                    ImGui::TableNextRow();
                    const ImVec4 base_vc = ImGui::GetStyleColorVec4(ImGuiCol_Text);
                    const ImVec4 amber_vc = hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme);
                    kpi(0, "Sent",   b1, base_vc);
                    kpi(1, "Recv",   b2, hb::ui::ok_fg(app.dark_theme));
                    kpi(2, "Loss",   b3, loss_pct > 0.0 ? hb::ui::err_fg(app.dark_theme) : hb::ui::ok_fg(app.dark_theme));
                    kpi(3, "Min",    b4, base_vc);
                    kpi(4, "Avg",    b5, amber_vc);
                    kpi(5, "Max",    b6, base_vc);
                    kpi(6, "Jitter", b7, base_vc);
                    ImGui::EndTable();
                }

                ImGui::Spacing();
                draw_sparkline(samples, app.dark_theme);
                ImGui::Spacing();

                const float tbl_h = std::max(100.0f, ImGui::GetContentRegionAvail().y - status_h);
                if (ImGui::BeginTable("PingLog", 4,
                                      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_ScrollY,
                                      ImVec2(0.0f, tbl_h))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Seq",    ImGuiTableColumnFlags_WidthFixed, 72.0f);
                    ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 108.0f);
                    ImGui::TableSetupColumn("RTT",    ImGuiTableColumnFlags_WidthFixed, 92.0f);
                    ImGui::TableSetupColumn("TTL / Detail", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                    ImGui::TableHeadersRow();

                    for (auto it = samples.rbegin(); it != samples.rend(); ++it) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImGui::Text("#%d", it->seq);
                        if (f.mono) ImGui::PopFont();

                        ImGui::TableSetColumnIndex(1);
                        hb::ui::draw_badge(it->ok ? "REPLY" : "TIMEOUT",
                                           it->ok ? hb::ui::ok_fg(app.dark_theme) : hb::ui::err_fg(app.dark_theme),
                                           app.dark_theme);

                        ImGui::TableSetColumnIndex(2);
                        if (it->ok) ImGui::Text("%d ms", it->rtt_ms);
                        else ImGui::TextDisabled("-");

                        ImGui::TableSetColumnIndex(3);
                        if (it->ok) ImGui::Text("TTL %d", it->ttl);
                        else ImGui::TextColored(hb::ui::err_fg(app.dark_theme), "%s", it->error.c_str());
                    }
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }

            // ==================== TAB 4: CONNECTIONS ====================
            if (ImGui::BeginTabItem("Connections", nullptr, tab_flags(3))) {
                if (app.pending_tab == 3) app.pending_tab = -1;
                app.active_tab = 3;

                if (ImGui::Button("Refresh")) {
                    app.connections = hb::net::list_active_connections();
                }
                hb::ui::same_line_wrap(135.0f, 8.0f);
                ImGui::Checkbox("Listening Only", &app.conn_listening_only);
                hb::ui::same_line_wrap(245.0f, 8.0f);
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Filter:");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(190.0f);
                ImGui::InputText("##ConnFilter", app.conn_filter_buf, sizeof(app.conn_filter_buf));
                hb::ui::same_line_wrap(115.0f, 8.0f);
                if (ImGui::Button("Export CSV...")) {
                    save_pick.kind = 2;
                    static const SDL_DialogFileFilter filters[] = {{"CSV files", "csv"}};
                    hb::ui::show_save_dialog(on_save_picked, &save_pick, window, filters, 1, "connections.csv");
                }

                ImGui::Spacing();
                const float tbl_h = std::max(140.0f, ImGui::GetContentRegionAvail().y - status_h);
                if (ImGui::BeginTable("ConnTable", 6,
                                      ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                      ImVec2(0.0f, tbl_h))) {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Proto",   ImGuiTableColumnFlags_WidthFixed, 64.0f);
                    ImGui::TableSetupColumn("Local",   ImGuiTableColumnFlags_WidthFixed, 175.0f);
                    ImGui::TableSetupColumn("Remote",  ImGuiTableColumnFlags_WidthFixed, 175.0f);
                    ImGui::TableSetupColumn("State",   ImGuiTableColumnFlags_WidthFixed, 118.0f);
                    ImGui::TableSetupColumn("PID",     ImGuiTableColumnFlags_WidthFixed, 72.0f);
                    ImGui::TableSetupColumn("Process", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                    ImGui::TableHeadersRow();

                    const std::string_view filt(app.conn_filter_buf);
                    for (const auto& c : app.connections) {
                        if (app.conn_listening_only && c.state != "LISTEN") continue;
                        if (!filt.empty()) {
                            const std::string lp = std::to_string(c.local_port);
                            const std::string rp = std::to_string(c.remote_port);
                            if (!contains_ci(c.process_name, filt) &&
                                !contains_ci(c.local_addr, filt) &&
                                !contains_ci(c.remote_addr, filt) &&
                                !contains_ci(lp, filt) && !contains_ci(rp, filt)) {
                                continue;
                            }
                        }
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImGui::TextUnformatted(c.proto.c_str());

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%s:%u", c.local_addr.c_str(), c.local_port);

                        ImGui::TableSetColumnIndex(2);
                        if (c.remote_addr == "*") ImGui::TextDisabled("*");
                        else if (c.remote_port > 0) ImGui::Text("%s:%u", c.remote_addr.c_str(), c.remote_port);
                        else ImGui::TextUnformatted(c.remote_addr.c_str());
                        if (f.mono) ImGui::PopFont();

                        ImGui::TableSetColumnIndex(3);
                        const ImVec4 st_col = (c.state == "LISTEN") ? hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme)
                                            : (c.state == "ESTABLISHED") ? hb::ui::ok_fg(app.dark_theme)
                                            : hb::ui::muted_fg(app.dark_theme);
                        ImGui::TextColored(st_col, "%s", c.state.c_str());

                        ImGui::TableSetColumnIndex(4);
                        if (f.mono) ImGui::PushFont(f.mono);
                        ImGui::Text("%u", c.pid);
                        if (f.mono) ImGui::PopFont();

                        ImGui::TableSetColumnIndex(5);
                        if (!c.process_name.empty()) ImGui::TextUnformatted(c.process_name.c_str());
                        else ImGui::TextDisabled("-");
                    }
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }

            // ==================== TAB 5: DNS & WOL ====================
            if (ImGui::BeginTabItem("DNS & WoL", nullptr, tab_flags(4))) {
                if (app.pending_tab == 4) app.pending_tab = -1;
                app.active_tab = 4;

                const float card_h = std::max(220.0f, ImGui::GetContentRegionAvail().y - status_h);
                if (ImGui::BeginTable("ToolsGrid", 2, ImGuiTableFlags_SizingStretchSame)) {
                    ImGui::TableNextRow();
                    // Left: DNS Lookup
                    ImGui::TableSetColumnIndex(0);
                    ImGui::BeginChild("DnsCard", ImVec2(0.0f, card_h), true);
                    if (f.bold) ImGui::PushFont(f.bold);
                    ImGui::TextUnformatted("Forward & Reverse DNS Lookup");
                    if (f.bold) ImGui::PopFont();
                    ImGui::Separator();
                    ImGui::Spacing();
                    ImGui::TextDisabled("Hostname or IPv4:");
                    ImGui::SetNextItemWidth(-100.0f);
                    ImGui::InputText("##DnsQuery", app.dns_query_buf, sizeof(app.dns_query_buf));
                    ImGui::SameLine();
                    const bool d_busy = app.dns_running.load();
                    ImGui::BeginDisabled(d_busy);
                    if (ImGui::Button(d_busy ? "Looking..." : "Lookup", ImVec2(88.0f, 0.0f))) {
                        app.start_dns_lookup();
                    }
                    ImGui::EndDisabled();

                    ImGui::Spacing();
                    hb::net::DnsLookupResult dr;
                    {
                        std::lock_guard<std::mutex> lock(app.dns_mutex);
                        dr = app.dns_res;
                    }
                    if (!dr.query.empty()) {
                        ImGui::TextDisabled("Query: %s  (%d ms)", dr.query.c_str(), dr.elapsed_ms);
                        if (!dr.error.empty()) {
                            ImGui::TextColored(hb::ui::err_fg(app.dark_theme), "%s", dr.error.c_str());
                        }
                        if (!dr.ptr_hostname.empty()) {
                            ImGui::Spacing();
                            ImGui::TextDisabled("Reverse PTR:");
                            if (f.mono) ImGui::PushFont(f.mono);
                            ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme),
                                               "%s", dr.ptr_hostname.c_str());
                            if (f.mono) ImGui::PopFont();
                        }
                        if (!dr.ipv4.empty()) {
                            ImGui::Spacing();
                            ImGui::TextDisabled("IPv4 Records:");
                            if (f.mono) ImGui::PushFont(f.mono);
                            for (const auto& ip : dr.ipv4) ImGui::TextUnformatted(ip.c_str());
                            if (f.mono) ImGui::PopFont();
                        }
                        if (!dr.ipv6.empty()) {
                            ImGui::Spacing();
                            ImGui::TextDisabled("IPv6 Records:");
                            if (f.mono) ImGui::PushFont(f.mono);
                            for (const auto& ip : dr.ipv6) ImGui::TextUnformatted(ip.c_str());
                            if (f.mono) ImGui::PopFont();
                        }
                    } else {
                        ImGui::TextDisabled("Uses the OS resolver (no external web APIs or telemetry).");
                    }
                    ImGui::EndChild();

                    // Right: Wake-on-LAN
                    ImGui::TableSetColumnIndex(1);
                    ImGui::BeginChild("WolCard", ImVec2(0.0f, card_h), true);
                    if (f.bold) ImGui::PushFont(f.bold);
                    ImGui::TextUnformatted("Wake-on-LAN (Magic Packet)");
                    if (f.bold) ImGui::PopFont();
                    ImGui::Separator();
                    ImGui::Spacing();
                    ImGui::TextDisabled("Target MAC Address (AA:BB:CC:DD:EE:FF):");
                    ImGui::SetNextItemWidth(-1.0f);
                    ImGui::InputText("##WolMac", app.wol_mac_buf, sizeof(app.wol_mac_buf));
                    ImGui::Spacing();
                    ImGui::TextDisabled("Broadcast IPv4:");
                    ImGui::SetNextItemWidth(180.0f);
                    ImGui::InputText("##WolBcast", app.wol_bcast_buf, sizeof(app.wol_bcast_buf));
                    ImGui::SameLine(0.0f, 12.0f);
                    ImGui::TextDisabled("Port:");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(80.0f);
                    ImGui::InputInt("##WolPort", &app.wol_port, 0, 0);
                    app.wol_port = std::clamp(app.wol_port, 1, 65535);

                    const std::string v = hb::net::lookup_mac_vendor(app.wol_mac_buf);
                    if (!v.empty()) {
                        ImGui::Spacing();
                        ImGui::TextDisabled("Detected Vendor: %s", v.c_str());
                    }

                    ImGui::Spacing();
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(hb::ui::kHazardAmber.x, hb::ui::kHazardAmber.y,
                                                                  hb::ui::kHazardAmber.z, app.dark_theme ? 0.28f : 0.24f));
                    if (ImGui::Button("Send Magic Packet", ImVec2(170.0f, 0.0f))) {
                        std::string err;
                        app.wol_ok = hb::net::send_wake_on_lan(
                            app.wol_mac_buf, app.wol_bcast_buf,
                            static_cast<std::uint16_t>(app.wol_port), &err);
                        app.wol_status = app.wol_ok
                            ? (std::string("Sent 102-byte magic packet to ") + app.wol_bcast_buf + ":" + std::to_string(app.wol_port))
                            : err;
                    }
                    ImGui::PopStyleColor();
                    if (!app.wol_status.empty()) {
                        ImGui::Spacing();
                        ImGui::TextColored(app.wol_ok ? hb::ui::ok_fg(app.dark_theme) : hb::ui::err_fg(app.dark_theme),
                                           "%s", app.wol_status.c_str());
                    }
                    ImGui::EndChild();
                    ImGui::EndTable();
                }
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }

        // Bottom status strip
        ImGui::Separator();
        if (!app.toast_msg.empty() && ImGui::GetTime() < app.toast_until) {
            ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "%s", app.toast_msg.c_str());
        } else {
            std::size_t host_cnt = 0;
            {
                std::lock_guard<std::mutex> lock(app.scan_mutex);
                host_cnt = app.scan_results.size();
            }
            ImGui::TextDisabled("Hosts: %zu   |   Connections: %zu   |   Zero daemons, zero telemetry   |   F1 Shortcuts",
                                host_cnt, app.connections.size());
        }

        hb::ui::draw_shortcuts_modal(app.show_shortcuts, "HazardBytes Net",
                                     kNetShortcuts, std::size(kNetShortcuts));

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

    if (screenshot_path.empty()) {
        prefs.set_bool("dark_theme", app.dark_theme);
        hb::ui::save_window(window, prefs);
        prefs.save(prefs_path);
    }
    SDL_HideWindow(window); // a lookup that is still running can take seconds to end
    app.join_threads();

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
