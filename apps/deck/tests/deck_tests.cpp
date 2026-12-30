#include "hb/deck/deck.hpp"
#include "hb/net/net.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#endif

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL [" << __LINE__ << "]: " #cond << '\n';                    \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    const auto tmp = std::filesystem::temp_directory_path() / "hb_deck_test_dir";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp, ec);

    // 1. save_deck / load_deck round-trip
    {
        hb::deck::DeckEntry e;
        e.id = "pve1";
        e.name = "Proxmox Node 01";
        e.group = "Homelab";
        e.kind = "Host";
        e.host = "192.168.1.15";
        e.ssh_port = 2222;
        e.ssh_user = "root";
        e.check_port = 8006;
        e.web_url = "https://192.168.1.15:8006";
        e.mac = "BC:24:11:50:7E:01";
        e.notes = "Line 1\nLine 2 \\ slash";
        e.snippets = {"qm list", "pct list"};

        const auto file = tmp / "deck.ini";
        CHECK(hb::deck::save_deck(file, {e}));
        const auto loaded = hb::deck::load_deck(file);
        CHECK(loaded.size() == 1);
        CHECK(loaded[0].name == "Proxmox Node 01");
        CHECK(loaded[0].ssh_port == 2222);
        CHECK(loaded[0].check_port == 8006);
        CHECK(loaded[0].notes == "Line 1\nLine 2 \\ slash");
        CHECK(loaded[0].snippets.size() == 2 && loaded[0].snippets[1] == "pct list");
    }

    // 2. import_ssh_config ignores wildcards
    {
        const auto cfg = tmp / "ssh_config";
        {
            std::ofstream out(cfg);
            out << "Host *\n  ServerAliveInterval 60\n\n"
                << "Host nas\n  HostName 192.168.1.10\n  User admin\n  Port 2202\n  IdentityFile ~/.ssh/id_nas\n";
        }
        const auto entries = hb::deck::import_ssh_config(cfg);
        CHECK(entries.size() == 1);
        CHECK(entries[0].name == "nas");
        CHECK(entries[0].host == "192.168.1.10");
        CHECK(entries[0].ssh_user == "admin");
        CHECK(entries[0].ssh_port == 2202);
        CHECK(entries[0].ssh_key == "~/.ssh/id_nas");
    }

    // 3. import_net_scan_csv
    {
        const auto csv = tmp / "lan.csv";
        {
            std::ofstream out(csv);
            out << "IP,Hostname,MAC,Vendor,RTT_ms,Method\n"
                << "192.168.1.24,pi-dns.lan,E4:5F:01:2B:91:F0,Raspberry Pi,2,ARP+ICMP\n";
        }
        const auto entries = hb::deck::import_net_scan_csv(csv);
        CHECK(entries.size() == 1);
        CHECK(entries[0].name == "pi-dns.lan");
        CHECK(entries[0].host == "192.168.1.24");
        CHECK(entries[0].mac == "E4:5F:01:2B:91:F0");
    }

    // 4. build_ssh_command_args
    {
        hb::deck::DeckEntry e;
        e.host = "10.0.0.5";
        e.ssh_user = "ops";
        e.ssh_port = 2222;
        e.ssh_key = "C:/keys/lab_ed25519";
        CHECK(hb::deck::build_ssh_command_args(e) == "ssh -p 2222 -i \"C:/keys/lab_ed25519\" ops@10.0.0.5");
    }

    // 5. Local folder health check
    {
        hb::deck::DeckEntry proj;
        proj.name = "Local Repo";
        proj.kind = "Project";
        proj.folder_path = tmp.string();
        const auto hr = hb::deck::check_entry_health(proj);
        CHECK(hr.state == hb::deck::HealthState::Local);
    }

    // 6. Live loopback TCP health check
#ifdef _WIN32
    {
        hb::net::ensure_winsock();
        SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(srv != INVALID_SOCKET);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        CHECK(bind(srv, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        CHECK(listen(srv, 1) == 0);
        int alen = sizeof(addr);
        CHECK(getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen) == 0);
        const int port = ntohs(addr.sin_port);

        hb::deck::DeckEntry svc;
        svc.name = "Loopback";
        svc.host = "127.0.0.1";
        svc.check_port = port;
        const auto hr = hb::deck::check_entry_health(svc, 500);
        closesocket(srv);
        CHECK(hr.state == hb::deck::HealthState::Up);
        CHECK(hr.rtt_ms >= 0);
    }
#endif

    std::filesystem::remove_all(tmp, ec);
#ifdef _WIN32
    // A list that exists but cannot be read is reported, so the app does not replace it with an empty one
    {
        std::error_code lock_ec;
        const auto locked = std::filesystem::temp_directory_path() / "hb_deck_locked.ini";
        hb::deck::DeckEntry e;
        e.id = "1";
        e.name = "Router";
        CHECK(hb::deck::save_deck(locked, {e}));
        bool unreadable = true;
        CHECK(hb::deck::load_deck(locked, &unreadable).size() == 1 && !unreadable);
        HANDLE h = CreateFileW(locked.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        CHECK(hb::deck::load_deck(locked, &unreadable).empty() && unreadable);
        CloseHandle(h);
        std::filesystem::remove(locked, lock_ec);
        CHECK(hb::deck::load_deck(locked, &unreadable).empty() && !unreadable); // the first start
    }
#endif

    std::cout << "All hb_deck_tests passed.\n";
    return 0;
}
