#include "hb/net/net.hpp"
#include "hb/files.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <iphlpapi.h>
#  include <ipexport.h>
#  include <icmpapi.h>
#  include <tlhelp32.h>
#endif

namespace hb::net {
namespace {

std::string trim(std::string_view sv) {
    std::size_t a = 0;
    while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    std::size_t b = sv.size();
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool parse_uint_strict(std::string_view s, unsigned long long max_val, unsigned long long& out) {
    if (s.empty()) return false;
    unsigned long long val = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        val = val * 10ULL + static_cast<unsigned long long>(c - '0');
        if (val > max_val) return false;
    }
    out = val;
    return true;
}

bool is_rfc1918(std::uint32_t ip_host) {
    const std::uint8_t a = static_cast<std::uint8_t>((ip_host >> 24) & 0xFF);
    const std::uint8_t b = static_cast<std::uint8_t>((ip_host >> 16) & 0xFF);
    if (a == 10) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    if (a == 192 && b == 168) return true;
    return false;
}

bool is_apipa(std::uint32_t ip_host) {
    const std::uint8_t a = static_cast<std::uint8_t>((ip_host >> 24) & 0xFF);
    const std::uint8_t b = static_cast<std::uint8_t>((ip_host >> 16) & 0xFF);
    return a == 169 && b == 254;
}

std::string csv_escape(std::string_view s) {
    bool need_quote = false;
    for (char c : s) {
        if (c == ',' || c == '"' || c == '\n' || c == '\r') {
            need_quote = true;
            break;
        }
    }
    if (!need_quote) return std::string(s);
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char c : s) {
        if (c == '"') out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

struct OuiEntry {
    const char* prefix; // 6 uppercase hex digits, no separators
    const char* vendor;
};

// Curated offline IEEE OUI prefixes (~115 common desktop, networking, NAS, printer & IoT vendors).
constexpr OuiEntry kOuiTable[] = {
    // Raspberry Pi
    {"B827EB", "Raspberry Pi"},
    {"DCA632", "Raspberry Pi"},
    {"E45F01", "Raspberry Pi"},
    {"28CDC1", "Raspberry Pi"},
    {"D83ADD", "Raspberry Pi"},
    // Ubiquiti
    {"00156D", "Ubiquiti"},
    {"002722", "Ubiquiti"},
    {"0418D6", "Ubiquiti"},
    {"18E829", "Ubiquiti"},
    {"24A43C", "Ubiquiti"},
    {"44D9E7", "Ubiquiti"},
    {"68D79A", "Ubiquiti"},
    {"7483C2", "Ubiquiti"},
    {"788A20", "Ubiquiti"},
    {"802AA8", "Ubiquiti"},
    {"B4FBE4", "Ubiquiti"},
    {"F09FC2", "Ubiquiti"},
    {"FC2B51", "Ubiquiti"},
    // Synology / QNAP
    {"001132", "Synology"},
    {"9009D0", "Synology"},
    {"00089B", "QNAP"},
    {"245EBE", "QNAP"},
    // Apple
    {"000393", "Apple"},
    {"001CB3", "Apple"},
    {"002500", "Apple"},
    {"003EE1", "Apple"},
    {"147DDA", "Apple"},
    {"28CFE9", "Apple"},
    {"3C0754", "Apple"},
    {"60F81D", "Apple"},
    {"70DEE2", "Apple"},
    {"8866A5", "Apple"},
    {"A45E60", "Apple"},
    {"ACBC32", "Apple"},
    {"BC52B7", "Apple"},
    {"F01898", "Apple"},
    // Dell
    {"001422", "Dell"},
    {"001AA0", "Dell"},
    {"14FEB5", "Dell"},
    {"180373", "Dell"},
    {"246E96", "Dell"},
    {"3417EB", "Dell"},
    {"54BF64", "Dell"},
    {"847BEB", "Dell"},
    {"D4BED9", "Dell"},
    {"F8BC12", "Dell"},
    // HP / HPE / Aruba
    {"0017A4", "HP"},
    {"001CC4", "HP"},
    {"3CD92B", "HP"},
    {"645106", "HP"},
    {"9CB654", "HP"},
    {"A0D3C1", "HP"},
    {"000B86", "HPE/Aruba"},
    {"24DE9A", "HPE/Aruba"},
    {"6CF37F", "HPE/Aruba"},
    // Lenovo
    {"0021CC", "Lenovo"},
    {"28D244", "Lenovo"},
    {"507B9D", "Lenovo"},
    {"54EE75", "Lenovo"},
    {"8C1645", "Lenovo"},
    {"C85B76", "Lenovo"},
    // Intel
    {"001B21", "Intel"},
    {"0022FA", "Intel"},
    {"3413E8", "Intel"},
    {"3C970E", "Intel"},
    {"58961D", "Intel"},
    {"681729", "Intel"},
    {"8C8D28", "Intel"},
    {"A434D9", "Intel"},
    {"B49691", "Intel"},
    {"DC5360", "Intel"},
    {"F48C50", "Intel"},
    // Realtek
    {"00E04C", "Realtek"},
    {"525400", "QEMU/Proxmox"},
    {"BC2411", "QEMU/Proxmox"},
    {"1C1B0D", "Realtek"},
    {"74DA38", "Realtek"},
    // Virtualization
    {"000569", "VMware"},
    {"000C29", "VMware"},
    {"001C14", "VMware"},
    {"005056", "VMware"},
    {"080027", "VirtualBox"},
    {"00155D", "Microsoft Hyper-V"},
    // Cisco / Meraki
    {"00000C", "Cisco"},
    {"001BD4", "Cisco"},
    {"0018BA", "Cisco"},
    {"002699", "Cisco"},
    {"0C8525", "Cisco"},
    {"E05FB9", "Cisco"},
    // Netgear / TP-Link / Asus / MikroTik
    {"000FB5", "Netgear"},
    {"00146C", "Netgear"},
    {"28C68E", "Netgear"},
    {"9C3DCF", "Netgear"},
    {"002719", "TP-Link"},
    {"14CC20", "TP-Link"},
    {"50C7BF", "TP-Link"},
    {"60E327", "TP-Link"},
    {"C025E9", "TP-Link"},
    {"049226", "Asus"},
    {"107B44", "Asus"},
    {"2C56DC", "Asus"},
    {"708BCD", "Asus"},
    {"4C5E0C", "MikroTik"},
    {"64D154", "MikroTik"},
    {"CC2DE0", "MikroTik"},
    // Printers (Brother / Canon / Epson)
    {"001BA9", "Brother"},
    {"008077", "Brother"},
    {"30055C", "Brother"},
    {"3C2AF4", "Brother"},
    {"001E8F", "Canon"},
    {"180CAC", "Canon"},
    {"000048", "Epson"},
    {"0026AB", "Epson"},
    // IoT / Media / Cameras / Misc
    {"240AC4", "Espressif"},
    {"30AEA4", "Espressif"},
    {"7C9EBD", "Espressif"},
    {"84CCA8", "Espressif"},
    {"A4CF12", "Espressif"},
    {"EC94CB", "Espressif"},
    {"001788", "Philips Hue"},
    {"000E58", "Sonos"},
    {"5CAAFD", "Sonos"},
    {"B8E937", "Sonos"},
    {"000D4B", "Roku"},
    {"B0A737", "Roku"},
    {"D83134", "Roku"},
    {"00408C", "Axis"},
    {"ACCC8E", "Axis"},
    {"B8A44F", "Axis"},
    {"1868CB", "Hikvision"},
    {"2857BE", "Hikvision"},
    {"4419B6", "Hikvision"},
    {"002590", "Supermicro"},
    {"0C42A1", "Mellanox"},
    {"0012FB", "Samsung"},
    {"3C5A37", "Samsung"},
    {"5C0A5B", "Samsung"},
    {"8C7712", "Samsung"},
    {"F4F5D8", "Google"},
    {"546009", "Google"},
    {"3C5AB4", "Google"},
    {"00FC8B", "Amazon"},
    {"40B4CD", "Amazon"},
    {"74C246", "Amazon"},
    {"001599", "Microsoft"},
    {"281878", "Microsoft"},
    {"00E091", "LG"},
    {"0013A9", "Sony"},
    {"001F32", "Nintendo"},
};

#ifdef _WIN32
std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

std::string ipv4_from_sockaddr(const SOCKADDR* sa) {
    if (!sa || sa->sa_family != AF_INET) return {};
    const auto* sin = reinterpret_cast<const SOCKADDR_IN*>(sa);
    return format_ipv4(ntohl(sin->sin_addr.s_addr));
}

const char* tcp_state_name(DWORD state) {
    switch (state) {
        case MIB_TCP_STATE_CLOSED:     return "CLOSED";
        case MIB_TCP_STATE_LISTEN:     return "LISTEN";
        case MIB_TCP_STATE_SYN_SENT:   return "SYN_SENT";
        case MIB_TCP_STATE_SYN_RCVD:   return "SYN_RCVD";
        case MIB_TCP_STATE_ESTAB:      return "ESTABLISHED";
        case MIB_TCP_STATE_FIN_WAIT1:  return "FIN_WAIT1";
        case MIB_TCP_STATE_FIN_WAIT2:  return "FIN_WAIT2";
        case MIB_TCP_STATE_CLOSE_WAIT: return "CLOSE_WAIT";
        case MIB_TCP_STATE_CLOSING:    return "CLOSING";
        case MIB_TCP_STATE_LAST_ACK:   return "LAST_ACK";
        case MIB_TCP_STATE_TIME_WAIT:  return "TIME_WAIT";
        case MIB_TCP_STATE_DELETE_TCB: return "DELETE_TCB";
        default:                       return "UNKNOWN";
    }
}

std::unordered_map<std::uint32_t, std::string> snapshot_process_names() {
    std::unordered_map<std::uint32_t, std::string> map;
    map[0] = "System Idle";
    map[4] = "System";
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return map;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            map[pe.th32ProcessID] = wide_to_utf8(pe.szExeFile);
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return map;
}

// Reads one of the Windows connection tables; it can grow between asking for the size and reading it.
template <typename Fn>
std::vector<std::uint8_t> read_table(Fn&& get) {
    ULONG size = 0;
    get(nullptr, &size);
    for (int attempt = 0; attempt < 5 && size > 0; ++attempt) {
        size += 4096;
        std::vector<std::uint8_t> buf(size);
        const DWORD rc = get(buf.data(), &size);
        if (rc == NO_ERROR) return buf;
        if (rc != ERROR_INSUFFICIENT_BUFFER) break;
    }
    return {};
}

std::string format_ipv6(const UCHAR (&addr)[16]) {
    char text[INET6_ADDRSTRLEN]{};
    in6_addr a{};
    std::memcpy(&a, addr, sizeof(a));
    return inet_ntop(AF_INET6, &a, text, sizeof(text)) != nullptr ? "[" + std::string(text) + "]" : std::string();
}

bool resolve_host_ipv4(const std::string& name, std::uint32_t& ip_net_order, std::string* err) {
    ensure_winsock();
    const std::string host = trim(name);
    std::uint32_t host_u32 = 0;
    if (parse_ipv4(host, host_u32)) {
        ip_net_order = htonl(host_u32);
        return true;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const int rc = getaddrinfo(host.c_str(), nullptr, &hints, &res);
    if (rc != 0 || !res) {
        if (err) *err = "Unable to resolve host: " + host;
        return false;
    }
    const auto* sin = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
    ip_net_order = sin->sin_addr.s_addr;
    freeaddrinfo(res);
    return true;
}

std::string reverse_dns_ipv4(std::uint32_t ip_net_order) {
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = ip_net_order;
    char host[NI_MAXHOST]{};
    const int rc = getnameinfo(reinterpret_cast<const sockaddr*>(&sa), sizeof(sa),
                               host, sizeof(host), nullptr, 0, NI_NAMEREQD);
    if (rc != 0) return {};
    return std::string(host);
}
#endif

} // namespace

void ensure_winsock() {
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
#endif
}

bool parse_ipv4(std::string_view s, std::uint32_t& host_order_out) {
    const std::string t = trim(s);
    std::uint32_t result = 0;
    std::size_t pos = 0;
    for (int part = 0; part < 4; ++part) {
        const std::size_t dot = (part < 3) ? t.find('.', pos) : std::string::npos;
        if (part < 3 && dot == std::string::npos) return false;
        const std::string_view seg = (part < 3)
                                         ? std::string_view(t).substr(pos, dot - pos)
                                         : std::string_view(t).substr(pos);
        unsigned long long oct = 0;
        if (!parse_uint_strict(seg, 255, oct)) return false;
        if (seg.size() > 1 && seg[0] == '0') return false;
        result = (result << 8) | static_cast<std::uint32_t>(oct);
        if (part < 3) pos = dot + 1;
    }
    host_order_out = result;
    return true;
}

std::string format_ipv4(std::uint32_t host_order) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                  (host_order >> 24) & 0xFFu,
                  (host_order >> 16) & 0xFFu,
                  (host_order >> 8) & 0xFFu,
                  host_order & 0xFFu);
    return std::string(buf);
}

std::vector<std::uint32_t> parse_cidr_or_range(std::string_view spec,
                                               std::size_t max_hosts,
                                               std::string* err) {
    const std::string t = trim(spec);
    if (t.empty()) {
        if (err) *err = "Enter an IP, CIDR (e.g. 192.168.1.0/24), or range.";
        return {};
    }

    const std::size_t slash = t.find('/');
    if (slash != std::string::npos) {
        std::uint32_t base = 0;
        if (!parse_ipv4(std::string_view(t).substr(0, slash), base)) {
            if (err) *err = "Invalid CIDR base IP address.";
            return {};
        }
        unsigned long long prefix = 0;
        if (!parse_uint_strict(std::string_view(t).substr(slash + 1), 32, prefix)) {
            if (err) *err = "Invalid CIDR prefix length (expected 0-32).";
            return {};
        }
        const std::uint64_t total = (prefix == 0) ? (1ULL << 32) : (1ULL << (32 - prefix));
        const std::uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));
        const std::uint32_t net = base & mask;
        std::uint64_t start = net;
        std::uint64_t end_incl = static_cast<std::uint64_t>(net) + total - 1;
        if (prefix <= 30) {
            start += 1;
            end_incl -= 1;
        }
        const std::uint64_t count = end_incl - start + 1;
        if (count > max_hosts) {
            if (err) *err = "Range has " + std::to_string(count) + " hosts (max " + std::to_string(max_hosts) + ").";
            return {};
        }
        std::vector<std::uint32_t> out;
        out.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t ip = start; ip <= end_incl; ++ip) {
            out.push_back(static_cast<std::uint32_t>(ip));
        }
        return out;
    }

    const std::size_t dash = t.find('-');
    if (dash != std::string::npos) {
        const std::string lhs = trim(std::string_view(t).substr(0, dash));
        const std::string rhs = trim(std::string_view(t).substr(dash + 1));
        std::uint32_t start = 0;
        if (!parse_ipv4(lhs, start)) {
            if (err) *err = "Invalid range start IP address.";
            return {};
        }
        std::uint32_t end_incl = 0;
        if (rhs.find('.') == std::string::npos) {
            unsigned long long last_oct = 0;
            if (!parse_uint_strict(rhs, 255, last_oct)) {
                if (err) *err = "Invalid shorthand end octet (expected 0-255).";
                return {};
            }
            end_incl = (start & 0xFFFFFF00u) | static_cast<std::uint32_t>(last_oct);
        } else if (!parse_ipv4(rhs, end_incl)) {
            if (err) *err = "Invalid range end IP address.";
            return {};
        }
        if (end_incl < start) {
            if (err) *err = "Range end IP must be >= start IP.";
            return {};
        }
        const std::uint64_t count = static_cast<std::uint64_t>(end_incl) - start + 1;
        if (count > max_hosts) {
            if (err) *err = "Range has " + std::to_string(count) + " hosts (max " + std::to_string(max_hosts) + ").";
            return {};
        }
        std::vector<std::uint32_t> out;
        out.reserve(static_cast<std::size_t>(count));
        for (std::uint64_t ip = start; ip <= end_incl; ++ip) {
            out.push_back(static_cast<std::uint32_t>(ip));
        }
        return out;
    }

    std::uint32_t single = 0;
    if (!parse_ipv4(t, single)) {
        if (err) *err = "Invalid IPv4 address, CIDR, or range.";
        return {};
    }
    return {single};
}

std::vector<std::uint16_t> parse_port_spec(std::string_view spec,
                                           std::size_t max_ports,
                                           std::string* err) {
    std::set<std::uint16_t> unique;
    std::size_t pos = 0;
    while (pos <= spec.size()) {
        const std::size_t comma = spec.find(',', pos);
        const std::string tok = trim((comma == std::string_view::npos)
                                         ? spec.substr(pos)
                                         : spec.substr(pos, comma - pos));
        if (!tok.empty()) {
            const std::size_t dash = tok.find('-');
            if (dash != std::string::npos) {
                unsigned long long a = 0, b = 0;
                if (!parse_uint_strict(trim(std::string_view(tok).substr(0, dash)), 65535, a) ||
                    !parse_uint_strict(trim(std::string_view(tok).substr(dash + 1)), 65535, b) ||
                    a == 0 || b == 0 || b < a) {
                    if (err) *err = "Invalid port range: " + tok;
                    return {};
                }
                for (unsigned long long p = a; p <= b; ++p) {
                    unique.insert(static_cast<std::uint16_t>(p));
                    if (unique.size() > max_ports) {
                        if (err) *err = "Too many ports (max " + std::to_string(max_ports) + ").";
                        return {};
                    }
                }
            } else {
                unsigned long long p = 0;
                if (!parse_uint_strict(tok, 65535, p) || p == 0) {
                    if (err) *err = "Invalid port: " + tok;
                    return {};
                }
                unique.insert(static_cast<std::uint16_t>(p));
                if (unique.size() > max_ports) {
                    if (err) *err = "Too many ports (max " + std::to_string(max_ports) + ").";
                    return {};
                }
            }
        }
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    if (unique.empty()) {
        if (err) *err = "Enter at least one port (1-65535).";
        return {};
    }
    return std::vector<std::uint16_t>(unique.begin(), unique.end());
}

bool is_udp_service(std::uint16_t port) {
    return port == 67 || port == 68 || port == 123 || port == 137 || port == 161 || port == 47808;
}

std::string service_name_for_port(std::uint16_t port) {
    switch (port) {
        case 20:    return "FTP-Data";
        case 21:    return "FTP";
        case 22:    return "SSH";
        case 23:    return "Telnet";
        case 25:    return "SMTP";
        case 53:    return "DNS";
        case 67:    return "DHCP-S";
        case 68:    return "DHCP-C";
        case 80:    return "HTTP";
        case 110:   return "POP3";
        case 123:   return "NTP";
        case 135:   return "RPC";
        case 137:   return "NetBIOS-NS";
        case 139:   return "NetBIOS";
        case 143:   return "IMAP";
        case 161:   return "SNMP";
        case 389:   return "LDAP";
        case 443:   return "HTTPS";
        case 445:   return "SMB";
        case 502:   return "Modbus";
        case 515:   return "LPD";
        case 548:   return "AFP";
        case 554:   return "RTSP";
        case 631:   return "IPP";
        case 993:   return "IMAPS";
        case 1433:  return "MSSQL";
        case 1883:  return "MQTT";
        case 3306:  return "MySQL";
        case 3389:  return "RDP";
        case 5000:  return "UPnP/HTTP";
        case 5432:  return "PostgreSQL";
        case 5900:  return "VNC";
        case 6379:  return "Redis";
        case 8000:  return "HTTP-Alt";
        case 8080:  return "HTTP-Proxy";
        case 8443:  return "HTTPS-Alt";
        case 9100:  return "Raw Print";
        case 27017: return "MongoDB";
        case 47808: return "BACnet";
        default:    return "";
    }
}

bool parse_mac_bytes(std::string_view mac, std::array<std::uint8_t, 6>& out) {
    std::string hex;
    hex.reserve(12);
    for (char c : mac) {
        if (c == ':' || c == '-' || c == '.' || std::isspace(static_cast<unsigned char>(c))) continue;
        if (hex_val(c) < 0) return false;
        hex.push_back(c);
    }
    if (hex.size() != 12) return false;
    for (std::size_t i = 0; i < 6; ++i) {
        out[i] = static_cast<std::uint8_t>((hex_val(hex[i * 2]) << 4) | hex_val(hex[i * 2 + 1]));
    }
    return true;
}

std::string format_mac(const std::uint8_t mac[6]) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return std::string(buf);
}

std::string lookup_mac_vendor(std::string_view mac) {
    std::array<std::uint8_t, 6> bytes{};
    if (!parse_mac_bytes(mac, bytes)) return {};
    char prefix[7];
    std::snprintf(prefix, sizeof(prefix), "%02X%02X%02X", bytes[0], bytes[1], bytes[2]);
    for (const auto& entry : kOuiTable) {
        if (std::strcmp(prefix, entry.prefix) == 0) {
            return std::string(entry.vendor);
        }
    }
    return {};
}

bool build_wol_packet(std::string_view mac, std::array<std::uint8_t, 102>& out) {
    std::array<std::uint8_t, 6> bytes{};
    if (!parse_mac_bytes(mac, bytes)) return false;
    out.fill(0xFFu);
    for (std::size_t i = 0; i < 16; ++i) {
        std::memcpy(out.data() + 6 + i * 6, bytes.data(), 6);
    }
    return true;
}

std::vector<AdapterInfo> list_adapters() {
    std::vector<AdapterInfo> out;
#ifdef _WIN32
    ensure_winsock();
    ULONG buf_len = 15000;
    std::vector<std::uint8_t> buf(buf_len);
    DWORD rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS, nullptr,
                                    reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &buf_len);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(buf_len);
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS, nullptr,
                                  reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &buf_len);
    }
    if (rc != NO_ERROR) return out;

    for (auto* aa = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); aa; aa = aa->Next) {
        if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        if (aa->OperStatus != IfOperStatusUp) continue;
        if (!aa->FirstUnicastAddress) continue;

        for (auto* ua = aa->FirstUnicastAddress; ua; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto* sin = reinterpret_cast<const SOCKADDR_IN*>(ua->Address.lpSockaddr);
            const std::uint32_t ip_h = ntohl(sin->sin_addr.s_addr);
            if (ip_h == 0) continue;

            AdapterInfo info;
            info.name = wide_to_utf8(aa->FriendlyName);
            info.description = wide_to_utf8(aa->Description);
            info.ipv4 = format_ipv4(ip_h);
            info.prefix_len = std::clamp<int>(ua->OnLinkPrefixLength, 1, 32);
            const std::uint32_t mask = (~0u << (32 - info.prefix_len));
            info.subnet_cidr = format_ipv4(ip_h & mask) + "/" + std::to_string(info.prefix_len);
            if (aa->FirstGatewayAddress && aa->FirstGatewayAddress->Address.lpSockaddr) {
                info.gateway = ipv4_from_sockaddr(aa->FirstGatewayAddress->Address.lpSockaddr);
            }
            if (aa->PhysicalAddressLength == 6) {
                info.mac = format_mac(aa->PhysicalAddress);
            }
            info.is_up = true;
            const std::string desc_low = [&]() {
                std::string d = info.description + " " + info.name;
                for (char& c : d) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                return d;
            }();
            const bool is_virt = desc_low.find("virtual") != std::string::npos ||
                                 desc_low.find("hyper-v") != std::string::npos ||
                                 desc_low.find("vmware") != std::string::npos ||
                                 desc_low.find("wsl") != std::string::npos ||
                                 desc_low.find("docker") != std::string::npos ||
                                 desc_low.find("loopback") != std::string::npos;
            info.is_lan = is_rfc1918(ip_h) && !is_apipa(ip_h) && !is_virt;
            out.push_back(std::move(info)); // an adapter can have several addresses
        }
    }

    std::sort(out.begin(), out.end(), [](const AdapterInfo& a, const AdapterInfo& b) {
        if (a.is_lan != b.is_lan) return a.is_lan > b.is_lan;
        const bool agw = !a.gateway.empty();
        const bool bgw = !b.gateway.empty();
        if (agw != bgw) return agw > bgw;
        return a.name < b.name;
    });
#endif
    return out;
}

std::vector<HostScanResult> scan_subnet(
    const std::vector<std::uint32_t>& ips,
    bool resolve_hostnames,
    int timeout_ms,
    std::atomic<int>& done_count,
    std::atomic<bool>& cancel,
    const std::function<void(const HostScanResult&)>& on_found) {
    done_count.store(0);
    std::vector<HostScanResult> results;
    if (ips.empty()) return results;

#ifdef _WIN32
    ensure_winsock();
    const int eff_timeout = std::clamp(timeout_ms, 80, 3000);
    const std::size_t n_threads = std::min<std::size_t>(32, ips.size());
    std::atomic<std::size_t> next_idx{0};
    std::mutex res_mutex;

    auto worker = [&]() {
        HANDLE icmp = IcmpCreateFile();
        std::array<char, 16> send_data{};
        std::memcpy(send_data.data(), "HazardBytesNet", 14);
        std::vector<std::uint8_t> reply_buf(sizeof(ICMP_ECHO_REPLY) + 64);

        while (!cancel.load(std::memory_order_relaxed)) {
            const std::size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= ips.size()) break;

            const std::uint32_t ip_h = ips[idx];
            const IPAddr dst = htonl(ip_h);

            bool arp_ok = false;
            std::uint8_t mac_raw[6]{};
            ULONG mac_arr[2]{};
            ULONG mac_len = 6;
            if (SendARP(dst, 0, mac_arr, &mac_len) == NO_ERROR && mac_len == 6) {
                std::memcpy(mac_raw, mac_arr, 6);
                arp_ok = true;
            }

            bool icmp_ok = false;
            int rtt_ms = -1;
            if (icmp != INVALID_HANDLE_VALUE) {
                const DWORD replies = IcmpSendEcho(
                    icmp, dst, send_data.data(), static_cast<WORD>(send_data.size()),
                    nullptr, reply_buf.data(), static_cast<DWORD>(reply_buf.size()),
                    static_cast<DWORD>(eff_timeout));
                if (replies > 0) {
                    const auto* rep = reinterpret_cast<const ICMP_ECHO_REPLY*>(reply_buf.data());
                    if (rep->Status == IP_SUCCESS) {
                        icmp_ok = true;
                        rtt_ms = static_cast<int>(rep->RoundTripTime);
                    }
                }
            }

            if (arp_ok || icmp_ok) {
                HostScanResult h;
                h.ip_u32 = ip_h;
                h.ip = format_ipv4(ip_h);
                if (arp_ok) {
                    h.mac = format_mac(mac_raw);
                    h.vendor = lookup_mac_vendor(h.mac);
                }
                if (arp_ok && icmp_ok) h.method = "ARP+ICMP";
                else if (arp_ok) h.method = "ARP";
                else h.method = "ICMP";
                h.rtt_ms = rtt_ms;
                if (resolve_hostnames && !cancel.load(std::memory_order_relaxed)) {
                    h.hostname = reverse_dns_ipv4(dst);
                }
                {
                    std::lock_guard<std::mutex> lock(res_mutex);
                    results.push_back(h);
                }
                if (on_found) on_found(h);
            }

            done_count.fetch_add(1, std::memory_order_relaxed);
        }

        if (icmp != INVALID_HANDLE_VALUE) IcmpCloseHandle(icmp);
    };

    std::vector<std::thread> threads;
    threads.reserve(n_threads);
    for (std::size_t i = 0; i < n_threads; ++i) threads.emplace_back(worker);
    for (auto& th : threads) th.join();

    std::sort(results.begin(), results.end(), [](const HostScanResult& a, const HostScanResult& b) {
        return a.ip_u32 < b.ip_u32;
    });
#else
    (void)resolve_hostnames;
    (void)timeout_ms;
    (void)cancel;
    (void)on_found;
    done_count.store(static_cast<int>(ips.size()));
#endif
    return results;
}

std::vector<PortProbeResult> probe_ports(
    const std::string& host,
    const std::vector<std::uint16_t>& ports,
    int timeout_ms,
    std::atomic<int>& done_count,
    std::atomic<bool>& cancel,
    std::string* err) {
    done_count.store(0);
    std::vector<PortProbeResult> results;
    if (ports.empty()) return results;

#ifdef _WIN32
    std::uint32_t ip_net = 0;
    if (!resolve_host_ipv4(host, ip_net, err)) {
        done_count.store(static_cast<int>(ports.size()));
        return results;
    }

    const int eff_timeout = std::clamp(timeout_ms, 50, 5000);
    const std::size_t n_threads = std::min<std::size_t>(32, ports.size());
    std::atomic<std::size_t> next_idx{0};
    results.resize(ports.size());

    auto worker = [&]() {
        while (!cancel.load(std::memory_order_relaxed)) {
            const std::size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= ports.size()) break;

            const std::uint16_t port = ports[idx];
            PortProbeResult pr;
            pr.port = port;
            pr.service = service_name_for_port(port);

            SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (sock != INVALID_SOCKET) {
                u_long nonblock = 1;
                ioctlsocket(sock, FIONBIO, &nonblock);

                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_addr.s_addr = ip_net;
                addr.sin_port = htons(port);

                const auto t0 = std::chrono::steady_clock::now();
                const int rc = connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
                if (rc == 0) {
                    pr.open = true;
                    pr.rtt_ms = static_cast<int>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0).count());
                } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
                    fd_set wfds, efds;
                    FD_ZERO(&wfds);
                    FD_ZERO(&efds);
                    FD_SET(sock, &wfds);
                    FD_SET(sock, &efds);
                    timeval tv{};
                    tv.tv_sec = eff_timeout / 1000;
                    tv.tv_usec = (eff_timeout % 1000) * 1000;
                    const int sel = select(0, nullptr, &wfds, &efds, &tv);
                    if (sel > 0 && FD_ISSET(sock, &wfds)) {
                        int so_err = 0;
                        int err_len = sizeof(so_err);
                        if (getsockopt(sock, SOL_SOCKET, SO_ERROR,
                                       reinterpret_cast<char*>(&so_err), &err_len) == 0 &&
                            so_err == 0) {
                            pr.open = true;
                            pr.rtt_ms = static_cast<int>(
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0).count());
                        }
                    }
                }
                closesocket(sock);
            }

            results[idx] = std::move(pr);
            done_count.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(n_threads);
    for (std::size_t i = 0; i < n_threads; ++i) threads.emplace_back(worker);
    for (auto& th : threads) th.join();

    // Remove unfilled slots if cancelled early.
    results.erase(std::remove_if(results.begin(), results.end(),
                                 [](const PortProbeResult& r) { return r.port == 0; }),
                  results.end());
    std::sort(results.begin(), results.end(), [](const PortProbeResult& a, const PortProbeResult& b) {
        return a.port < b.port;
    });
#else
    (void)host;
    (void)timeout_ms;
    (void)cancel;
    done_count.store(static_cast<int>(ports.size()));
#endif
    return results;
}

PingSample ping_once(const std::string& host, int seq, int timeout_ms) {
    PingSample sample;
    sample.seq = seq;
#ifdef _WIN32
    std::uint32_t ip_net = 0;
    if (!resolve_host_ipv4(host, ip_net, &sample.error)) {
        return sample;
    }
    HANDLE icmp = IcmpCreateFile();
    if (icmp == INVALID_HANDLE_VALUE) {
        sample.error = "IcmpCreateFile failed";
        return sample;
    }
    char payload[] = "HazardBytesPing!";
    std::vector<std::uint8_t> reply_buf(sizeof(ICMP_ECHO_REPLY) + sizeof(payload) + 32);
    const DWORD replies = IcmpSendEcho(
        icmp, ip_net, payload, static_cast<WORD>(sizeof(payload) - 1),
        nullptr, reply_buf.data(), static_cast<DWORD>(reply_buf.size()),
        static_cast<DWORD>(std::clamp(timeout_ms, 100, 10000)));
    if (replies > 0) {
        const auto* rep = reinterpret_cast<const ICMP_ECHO_REPLY*>(reply_buf.data());
        if (rep->Status == IP_SUCCESS) {
            sample.ok = true;
            sample.rtt_ms = static_cast<int>(rep->RoundTripTime);
            sample.ttl = static_cast<int>(rep->Options.Ttl);
        } else if (rep->Status == IP_REQ_TIMED_OUT) {
            sample.error = "Request timed out";
        } else {
            sample.error = "ICMP status " + std::to_string(rep->Status);
        }
    } else {
        const DWORD gle = GetLastError();
        sample.error = (gle == IP_REQ_TIMED_OUT) ? "Request timed out" : ("ICMP error " + std::to_string(gle));
    }
    IcmpCloseHandle(icmp);
#else
    (void)host;
    (void)timeout_ms;
    sample.error = "Unsupported platform";
#endif
    return sample;
}

std::vector<ActiveConnection> list_active_connections() {
    std::vector<ActiveConnection> out;
#ifdef _WIN32
    ensure_winsock();
    const auto proc_names = snapshot_process_names();
    auto name_for_pid = [&](std::uint32_t pid) -> std::string {
        const auto it = proc_names.find(pid);
        return (it != proc_names.end()) ? it->second : "";
    };

    auto add = [&](const char* proto, std::string local, DWORD local_port, std::string remote, DWORD remote_port,
                   const char* state, DWORD pid) {
        ActiveConnection c;
        c.proto = proto;
        c.local_addr = std::move(local);
        c.local_port = ntohs(static_cast<u_short>(local_port & 0xFFFFu));
        c.remote_addr = std::move(remote);
        c.remote_port = ntohs(static_cast<u_short>(remote_port & 0xFFFFu));
        c.state = state;
        c.pid = pid;
        c.process_name = name_for_pid(pid);
        out.push_back(std::move(c));
    };
    auto tcp = [](ULONG family) {
        return read_table([family](void* p, ULONG* n) { return GetExtendedTcpTable(p, n, TRUE, family, TCP_TABLE_OWNER_PID_ALL, 0); });
    };
    auto udp = [](ULONG family) {
        return read_table([family](void* p, ULONG* n) { return GetExtendedUdpTable(p, n, TRUE, family, UDP_TABLE_OWNER_PID, 0); });
    };
    auto remote_port = [](DWORD state, DWORD port) { return state == MIB_TCP_STATE_LISTEN ? 0 : port; };

    if (const auto buf = tcp(AF_INET); !buf.empty()) {
        const auto* t = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < t->dwNumEntries; ++i) {
            const auto& r = t->table[i];
            add("TCP", format_ipv4(ntohl(r.dwLocalAddr)), r.dwLocalPort, format_ipv4(ntohl(r.dwRemoteAddr)),
                remote_port(r.dwState, r.dwRemotePort), tcp_state_name(r.dwState), r.dwOwningPid);
        }
    }
    if (const auto buf = tcp(AF_INET6); !buf.empty()) {
        const auto* t = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < t->dwNumEntries; ++i) {
            const auto& r = t->table[i];
            add("TCP", format_ipv6(r.ucLocalAddr), r.dwLocalPort, format_ipv6(r.ucRemoteAddr),
                remote_port(r.dwState, r.dwRemotePort), tcp_state_name(r.dwState), r.dwOwningPid);
        }
    }
    if (const auto buf = udp(AF_INET); !buf.empty()) {
        const auto* t = reinterpret_cast<const MIB_UDPTABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < t->dwNumEntries; ++i) {
            const auto& r = t->table[i];
            add("UDP", format_ipv4(ntohl(r.dwLocalAddr)), r.dwLocalPort, "*", 0, "LISTEN", r.dwOwningPid);
        }
    }
    if (const auto buf = udp(AF_INET6); !buf.empty()) {
        const auto* t = reinterpret_cast<const MIB_UDP6TABLE_OWNER_PID*>(buf.data());
        for (DWORD i = 0; i < t->dwNumEntries; ++i) {
            const auto& r = t->table[i];
            add("UDP", format_ipv6(r.ucLocalAddr), r.dwLocalPort, "*", 0, "LISTEN", r.dwOwningPid);
        }
    }
#endif
    return out;
}

DnsLookupResult dns_lookup(const std::string& query) {
    DnsLookupResult res;
    res.query = trim(query);
    if (res.query.empty()) {
        res.error = "Enter a hostname or IP address.";
        return res;
    }
#ifdef _WIN32
    ensure_winsock();
    const auto t0 = std::chrono::steady_clock::now();

    std::uint32_t ip_h = 0;
    if (parse_ipv4(res.query, ip_h)) {
        res.ipv4.push_back(res.query);
        res.ptr_hostname = reverse_dns_ipv4(htonl(ip_h));
        if (res.ptr_hostname.empty()) res.error = "No PTR record found.";
    } else {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* ai = nullptr;
        const int rc = getaddrinfo(res.query.c_str(), nullptr, &hints, &ai);
        if (rc != 0 || !ai) {
            res.error = "DNS resolution failed (code " + std::to_string(rc) + ").";
        } else {
            for (addrinfo* p = ai; p; p = p->ai_next) {
                char ipbuf[INET6_ADDRSTRLEN]{};
                if (p->ai_family == AF_INET) {
                    const auto* s = reinterpret_cast<const sockaddr_in*>(p->ai_addr);
                    if (inet_ntop(AF_INET, &s->sin_addr, ipbuf, sizeof(ipbuf))) {
                        std::string v(ipbuf);
                        if (std::find(res.ipv4.begin(), res.ipv4.end(), v) == res.ipv4.end()) {
                            res.ipv4.push_back(std::move(v));
                        }
                    }
                } else if (p->ai_family == AF_INET6) {
                    const auto* s = reinterpret_cast<const sockaddr_in6*>(p->ai_addr);
                    if (inet_ntop(AF_INET6, &s->sin6_addr, ipbuf, sizeof(ipbuf))) {
                        std::string v(ipbuf);
                        if (std::find(res.ipv6.begin(), res.ipv6.end(), v) == res.ipv6.end()) {
                            res.ipv6.push_back(std::move(v));
                        }
                    }
                }
            }
            freeaddrinfo(ai);
            std::uint32_t first_ip_h = 0;
            if (!res.ipv4.empty() && parse_ipv4(res.ipv4[0], first_ip_h)) {
                res.ptr_hostname = reverse_dns_ipv4(htonl(first_ip_h));
            }
        }
    }

    res.elapsed_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count());
#else
    res.error = "Unsupported platform";
#endif
    return res;
}

bool send_wake_on_lan(std::string_view mac,
                      std::string_view broadcast_ip,
                      std::uint16_t port,
                      std::string* err) {
    std::array<std::uint8_t, 102> pkt{};
    if (!build_wol_packet(mac, pkt)) {
        if (err) *err = "Invalid MAC address format.";
        return false;
    }
#ifdef _WIN32
    ensure_winsock();
    std::uint32_t ip_h = 0;
    if (!parse_ipv4(broadcast_ip, ip_h)) {
        if (err) *err = "Invalid broadcast IPv4 address.";
        return false;
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(ip_h);
    dst.sin_port = htons(port);

    int last_error = 0;
    auto send_from = [&](const std::uint32_t* source_ip) {
        SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) {
            last_error = WSAGetLastError();
            return false;
        }
        BOOL yes = TRUE;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
        bool ok = true;
        if (source_ip != nullptr) {
            sockaddr_in src{};
            src.sin_family = AF_INET;
            src.sin_addr.s_addr = htonl(*source_ip);
            ok = bind(sock, reinterpret_cast<const sockaddr*>(&src), sizeof(src)) == 0;
        }
        ok = ok && sendto(sock, reinterpret_cast<const char*>(pkt.data()), static_cast<int>(pkt.size()), 0,
                          reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == static_cast<int>(pkt.size());
        if (!ok) last_error = WSAGetLastError();
        closesocket(sock);
        return ok;
    };

    // Windows sends 255.255.255.255 out of one adapter only, which is often Wi-Fi and not the
    // cable the machine is on, so send it from every adapter.
    bool sent = false;
    if (ip_h == 0xFFFFFFFFu) {
        for (const auto& adapter : list_adapters()) {
            std::uint32_t source = 0;
            if (parse_ipv4(adapter.ipv4, source) && send_from(&source)) sent = true;
        }
    }
    if (!sent) sent = send_from(nullptr);
    if (!sent && err) *err = "Failed to send magic packet (WSA " + std::to_string(last_error) + ").";
    return sent;
#else
    (void)broadcast_ip;
    (void)port;
    if (err) *err = "Unsupported platform";
    return false;
#endif
}

bool export_hosts_csv(const std::filesystem::path& path,
                      const std::vector<HostScanResult>& hosts) {
    std::ostringstream out;
    out << "IP,Hostname,MAC,Vendor,RTT_ms,Method\n";
    for (const auto& h : hosts) {
        out << csv_escape(h.ip) << ','
            << csv_escape(h.hostname) << ','
            << csv_escape(h.mac) << ','
            << csv_escape(h.vendor) << ','
            << (h.rtt_ms >= 0 ? std::to_string(h.rtt_ms) : "") << ','
            << csv_escape(h.method) << '\n';
    }
    return write_file_atomic(path, out.str());
}

bool export_connections_csv(const std::filesystem::path& path,
                            const std::vector<ActiveConnection>& conns) {
    std::ostringstream out;
    out << "Proto,Local_IP,Local_Port,Remote_IP,Remote_Port,State,PID,Process\n";
    for (const auto& c : conns) {
        out << csv_escape(c.proto) << ','
            << csv_escape(c.local_addr) << ','
            << c.local_port << ','
            << csv_escape(c.remote_addr) << ','
            << c.remote_port << ','
            << csv_escape(c.state) << ','
            << c.pid << ','
            << csv_escape(c.process_name) << '\n';
    }
    return write_file_atomic(path, out.str());
}

} // namespace hb::net
