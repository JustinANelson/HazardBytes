#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace hb::net {

struct AdapterInfo {
    std::string name;
    std::string description;
    std::string ipv4;
    std::string subnet_cidr;
    std::string gateway;
    std::string mac;
    int prefix_len = 24;
    bool is_lan = false;
    bool is_up = false;
};

struct HostScanResult {
    std::uint32_t ip_u32 = 0; // host byte order
    std::string ip;
    std::string hostname;
    std::string mac;
    std::string vendor;
    std::string method; // "ARP+ICMP", "ARP", "ICMP"
    int rtt_ms = -1;
};

struct PortProbeResult {
    std::uint16_t port = 0;
    std::string service;
    bool open = false;
    int rtt_ms = -1;
};

struct PingSample {
    int seq = 0;
    bool ok = false;
    int rtt_ms = -1;
    int ttl = 0;
    std::string error;
};

struct ActiveConnection {
    std::string proto;       // "TCP" or "UDP"
    std::string local_addr;
    std::string remote_addr;
    std::string state;
    std::string process_name;
    std::uint16_t local_port = 0;
    std::uint16_t remote_port = 0;
    std::uint32_t pid = 0;
};

struct DnsLookupResult {
    std::string query;
    std::string ptr_hostname;
    std::string error;
    std::vector<std::string> ipv4;
    std::vector<std::string> ipv6;
    int elapsed_ms = 0;
};

void ensure_winsock();

bool parse_ipv4(std::string_view s, std::uint32_t& host_order_out);
std::string format_ipv4(std::uint32_t host_order);

std::vector<std::uint32_t> parse_cidr_or_range(std::string_view spec,
                                               std::size_t max_hosts = 1024,
                                               std::string* err = nullptr);

std::vector<std::uint16_t> parse_port_spec(std::string_view spec,
                                           std::size_t max_ports = 2048,
                                           std::string* err = nullptr);

std::string service_name_for_port(std::uint16_t port);

// Services that answer on UDP, such as BACnet/IP: a TCP probe says nothing about them.
bool is_udp_service(std::uint16_t port);

bool parse_mac_bytes(std::string_view mac, std::array<std::uint8_t, 6>& out);
std::string format_mac(const std::uint8_t mac[6]);
std::string lookup_mac_vendor(std::string_view mac);
bool build_wol_packet(std::string_view mac, std::array<std::uint8_t, 102>& out);

std::vector<AdapterInfo> list_adapters();

std::vector<HostScanResult> scan_subnet(
    const std::vector<std::uint32_t>& ips,
    bool resolve_hostnames,
    int timeout_ms,
    std::atomic<int>& done_count,
    std::atomic<bool>& cancel,
    const std::function<void(const HostScanResult&)>& on_found = nullptr);

std::vector<PortProbeResult> probe_ports(
    const std::string& host,
    const std::vector<std::uint16_t>& ports,
    int timeout_ms,
    std::atomic<int>& done_count,
    std::atomic<bool>& cancel,
    std::string* err = nullptr); // set if the host name is unknown

PingSample ping_once(const std::string& host, int seq, int timeout_ms = 1000);

std::vector<ActiveConnection> list_active_connections();

DnsLookupResult dns_lookup(const std::string& query);

bool send_wake_on_lan(std::string_view mac,
                      std::string_view broadcast_ip = "255.255.255.255",
                      std::uint16_t port = 9,
                      std::string* err = nullptr);

bool export_hosts_csv(const std::filesystem::path& path,
                      const std::vector<HostScanResult>& hosts);

bool export_connections_csv(const std::filesystem::path& path,
                            const std::vector<ActiveConnection>& conns);

} // namespace hb::net
