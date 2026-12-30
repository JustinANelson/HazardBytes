#include "hb/net/net.hpp"

#include <atomic>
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
#endif

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL [" << __LINE__ << "]: " #cond << '\n';                    \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    // 1. parse_ipv4 & format_ipv4
    {
        std::uint32_t ip = 0;
        CHECK(hb::net::parse_ipv4("192.168.1.42", ip));
        CHECK(hb::net::format_ipv4(ip) == "192.168.1.42");
        CHECK(!hb::net::parse_ipv4("999.1.1.1", ip));
        CHECK(!hb::net::parse_ipv4("192.168.1", ip));
        CHECK(!hb::net::parse_ipv4("192.168.01.1", ip));
        CHECK(!hb::net::parse_ipv4("abc.def.ghi.jkl", ip));
    }

    // 2. parse_cidr_or_range
    {
        std::string err;
        auto r24 = hb::net::parse_cidr_or_range("192.168.1.0/24", 1024, &err);
        CHECK(r24.size() == 254);
        CHECK(hb::net::format_ipv4(r24.front()) == "192.168.1.1");
        CHECK(hb::net::format_ipv4(r24.back()) == "192.168.1.254");

        auto r30 = hb::net::parse_cidr_or_range("10.0.0.0/30", 1024, &err);
        CHECK(r30.size() == 2);
        CHECK(hb::net::format_ipv4(r30[0]) == "10.0.0.1");
        CHECK(hb::net::format_ipv4(r30[1]) == "10.0.0.2");

        auto r32 = hb::net::parse_cidr_or_range("10.0.0.5/32", 1024, &err);
        CHECK(r32.size() == 1);
        CHECK(hb::net::format_ipv4(r32[0]) == "10.0.0.5");

        auto rfull = hb::net::parse_cidr_or_range("192.168.1.1-192.168.1.10", 1024, &err);
        CHECK(rfull.size() == 10);

        auto rshort = hb::net::parse_cidr_or_range("192.168.1.10-20", 1024, &err);
        CHECK(rshort.size() == 11);
        CHECK(hb::net::format_ipv4(rshort.front()) == "192.168.1.10");
        CHECK(hb::net::format_ipv4(rshort.back()) == "192.168.1.20");

        err.clear();
        auto rcap = hb::net::parse_cidr_or_range("10.0.0.0/16", 1024, &err);
        CHECK(rcap.empty());
        CHECK(!err.empty());
    }

    // 3. parse_port_spec & deduplication
    {
        std::string err;
        auto ports = hb::net::parse_port_spec("443,22,80,8000-8002,80", 1024, &err);
        CHECK(ports.size() == 6);
        CHECK(ports[0] == 22 && ports[1] == 80 && ports[2] == 443 &&
              ports[3] == 8000 && ports[4] == 8001 && ports[5] == 8002);
        CHECK(hb::net::parse_port_spec("0,70000", 1024, &err).empty());
    }

    // 4. service_name_for_port
    {
        CHECK(hb::net::service_name_for_port(22) == "SSH");
        CHECK(hb::net::service_name_for_port(443) == "HTTPS");
        CHECK(hb::net::service_name_for_port(3389) == "RDP");
        CHECK(hb::net::service_name_for_port(47808) == "BACnet");
    }

    // 5. lookup_mac_vendor across separators
    {
        CHECK(hb::net::lookup_mac_vendor("B8:27:EB:11:22:33") == "Raspberry Pi");
        CHECK(hb::net::lookup_mac_vendor("f0-9f-c2-aa-bb-cc") == "Ubiquiti");
        CHECK(hb::net::lookup_mac_vendor("ACBC32112233") == "Apple");
        CHECK(hb::net::lookup_mac_vendor("02:11:22:33:44:55").empty());
    }

    // 6. build_wol_packet (102 bytes: 6x 0xFF + 16x MAC)
    {
        std::array<std::uint8_t, 102> pkt{};
        CHECK(hb::net::build_wol_packet("AA:BB:CC:DD:EE:FF", pkt));
        for (int i = 0; i < 6; ++i) CHECK(pkt[i] == 0xFFu);
        const std::uint8_t expected_mac[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
        for (int rep = 0; rep < 16; ++rep) {
            CHECK(std::memcmp(pkt.data() + 6 + rep * 6, expected_mac, 6) == 0);
        }
        CHECK(!hb::net::build_wol_packet("not-a-mac", pkt));
    }

    // 7. list_adapters & list_active_connections execute cleanly
    {
        (void)hb::net::list_adapters();
        auto conns = hb::net::list_active_connections();
        (void)conns;
    }

    // 8. Live loopback TCP port probe against ephemeral listener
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
        const std::uint16_t open_port = ntohs(addr.sin_port);

        std::atomic<int> done{0};
        std::atomic<bool> cancel{false};
        auto res = hb::net::probe_ports("127.0.0.1", {open_port}, 500, done, cancel);
        closesocket(srv);
        CHECK(res.size() == 1);
        CHECK(res[0].port == open_port);
        CHECK(res[0].open);
        CHECK(res[0].rtt_ms >= 0);
    }
#endif

    // 8b. An unknown host is reported instead of looking like "no open ports"
    {
        std::atomic<int> done{0};
        std::atomic<bool> cancel{false};
        std::string err;
        CHECK(hb::net::probe_ports("999.1.1.1", {80}, 100, done, cancel, &err).empty());
        CHECK(!err.empty());
        CHECK(hb::net::is_udp_service(47808) && !hb::net::is_udp_service(502));
    }

#ifdef _WIN32
    // 8c. IPv6 listeners are in the connection list too
    {
        SOCKET srv = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_addr.s6_addr[15] = 1; // ::1
        if (srv != INVALID_SOCKET && bind(srv, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
            CHECK(listen(srv, 1) == 0);
            int len = sizeof(addr);
            CHECK(getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
            bool found = false;
            for (const auto& c : hb::net::list_active_connections()) {
                found |= c.local_addr == "[::1]" && c.local_port == ntohs(addr.sin6_port) && c.state == "LISTEN";
            }
            CHECK(found);
        }
        if (srv != INVALID_SOCKET) closesocket(srv);
    }
#endif

    // 9. CSV exports
    {
        const auto tmp = std::filesystem::temp_directory_path() / "hb_net_test_dir";
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
        std::filesystem::create_directories(tmp, ec);
        const auto hcsv = tmp / "hosts.csv";
        const auto ccsv = tmp / "conns.csv";
        CHECK(hb::net::export_hosts_csv(hcsv, {{0, "192.168.1.1", "gw.lan", "F0:9F:C2:00:00:01", "Ubiquiti", "ARP+ICMP", 1}}));
        CHECK(hb::net::export_connections_csv(ccsv, {{"TCP", "127.0.0.1", "0.0.0.0", "LISTEN", "test.exe", 8080, 0, 1234}}));
        CHECK(std::filesystem::file_size(hcsv, ec) > 20);
        CHECK(std::filesystem::file_size(ccsv, ec) > 20);
        std::filesystem::remove_all(tmp, ec);
    }

    std::cout << "All hb_net_tests passed.\n";
    return 0;
}
