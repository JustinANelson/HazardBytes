#include "hb/drop/drop.hpp"
#include "hb/hash.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <sstream>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#endif

namespace hb::drop {
namespace {

constexpr std::uint8_t kMagic[4] = {'H', 'B', 'D', '1'};
constexpr std::uint8_t kTypeFile = 1;
constexpr std::uint8_t kTypeText = 2;

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::string hash_pin(const std::string& pin) {
    return hb::sha256_bytes_hex(reinterpret_cast<const std::uint8_t*>(pin.data()), pin.size());
}

bool classify_ipv4(const std::string& ip, std::string& tag, bool& is_lan) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (std::sscanf(ip.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) {
        tag = "Other";
        is_lan = false;
        return false;
    }
    if (a == 127) {
        tag = "Loopback";
        is_lan = false;
        return true;
    }
    if (a == 192 && b == 168) {
        tag = "LAN";
        is_lan = true;
        return true;
    }
    if (a == 10) {
        tag = "LAN";
        is_lan = true;
        return true;
    }
    if (a == 172 && b >= 16 && b <= 31) {
        tag = "LAN";
        is_lan = true;
        return true;
    }
    if (a == 100 && b >= 64 && b <= 127) {
        tag = "VPN / CGNAT";
        is_lan = false;
        return true;
    }
    if (a == 169 && b == 254) {
        tag = "Link-Local";
        is_lan = false;
        return true;
    }
    tag = "Adapter";
    is_lan = false;
    return true;
}

#ifdef _WIN32

void ensure_wsa() {
    static const bool ok = []() {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)ok;
}

bool send_all(SOCKET s, const void* data, std::size_t len) {
    const auto* p = static_cast<const char*>(data);
    while (len > 0) {
        const int sent = send(s, p, static_cast<int>(std::min<std::size_t>(len, 65536)), 0);
        if (sent <= 0) return false;
        p += sent;
        len -= static_cast<std::size_t>(sent);
    }
    return true;
}

bool recv_all(SOCKET s, void* data, std::size_t len) {
    auto* p = static_cast<char*>(data);
    while (len > 0) {
        const int got = recv(s, p, static_cast<int>(std::min<std::size_t>(len, 65536)), 0);
        if (got <= 0) return false;
        p += got;
        len -= static_cast<std::size_t>(got);
    }
    return true;
}

bool send_u32(SOCKET s, std::uint32_t v) {
    const std::uint32_t n = htonl(v);
    return send_all(s, &n, 4);
}

bool recv_u32(SOCKET s, std::uint32_t& v) {
    std::uint32_t n = 0;
    if (!recv_all(s, &n, 4)) return false;
    v = ntohl(n);
    return true;
}

bool send_u64(SOCKET s, std::uint64_t v) {
    std::uint8_t b[8];
    for (int i = 7; i >= 0; --i) b[7 - i] = static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu);
    return send_all(s, b, 8);
}

bool recv_u64(SOCKET s, std::uint64_t& v) {
    std::uint8_t b[8];
    if (!recv_all(s, b, 8)) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | b[i];
    return true;
}

std::string sanitize_filename(const std::string& name) {
    std::filesystem::path p(name);
    std::string base = p.filename().string();
    for (char& ch : base) {
        if (ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
            ch = '_';
        }
    }
    return base.empty() ? "received.bin" : base;
}

DropTransferResult send_payload(const std::string& host,
                                std::uint16_t port,
                                const std::string& pin,
                                std::uint8_t type,
                                const std::string& name,
                                std::uint64_t payload_size,
                                const std::string& payload_sha256,
                                const std::function<bool(SOCKET)>& writer,
                                bool* skipped_out = nullptr) {
    DropTransferResult res{};
    if (skipped_out) *skipped_out = false;
    ensure_wsa();

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addrs = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &addrs) != 0 || !addrs) {
        res.error = "Unable to resolve host IP.";
        return res;
    }

    SOCKET sock = socket(addrs->ai_family, addrs->ai_socktype, addrs->ai_protocol);
    if (sock == INVALID_SOCKET) {
        freeaddrinfo(addrs);
        res.error = "Socket creation failed.";
        return res;
    }

    const int rc = connect(sock, addrs->ai_addr, static_cast<int>(addrs->ai_addrlen));
    freeaddrinfo(addrs);
    if (rc == SOCKET_ERROR) {
        closesocket(sock);
        res.error = "Connection refused (is receiver listening on the same LAN?).";
        return res;
    }

    const std::string pin_hash = hash_pin(pin);
    bool ok = send_all(sock, kMagic, 4) &&
              send_all(sock, pin_hash.data(), 64) &&
              send_all(sock, &type, 1) &&
              send_u32(sock, static_cast<std::uint32_t>(name.size())) &&
              send_all(sock, name.data(), name.size()) &&
              send_u64(sock, payload_size) &&
              send_all(sock, payload_sha256.data(), 64) &&
              writer(sock);

    std::uint8_t ack = 0;
    if (ok && recv_all(sock, &ack, 1)) {
        if (ack == 'O') {
            res.ok = true;
            res.bytes_sent = payload_size;
            res.files_sent = (type == kTypeFile) ? 1 : 0;
        } else if (ack == 'S') {
            res.ok = true;
            res.files_skipped = 1;
            if (skipped_out) *skipped_out = true;
        } else if (ack == 'P') {
            res.error = "Rejected: wrong PIN.";
        } else if (ack == 'H') {
            res.error = "Rejected: SHA-256 verification failed.";
        } else {
            res.error = "Receiver rejected transfer.";
        }
    } else if (ok) {
        res.error = "Receiver closed connection before acknowledging.";
    } else {
        res.error = "Network write failed.";
    }

    closesocket(sock);
    return res;
}

#endif // _WIN32

} // namespace

std::vector<NetAdapter> list_local_adapters() {
    std::vector<NetAdapter> out;
    std::unordered_set<std::string> seen;
#ifdef _WIN32
    ensure_wsa();
    char hostname[256]{};
    if (gethostname(hostname, sizeof(hostname)) == 0) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* res = nullptr;
        if (getaddrinfo(hostname, nullptr, &hints, &res) == 0) {
            for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
                char ipbuf[64]{};
                auto* sin = reinterpret_cast<sockaddr_in*>(p->ai_addr);
                if (inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf))) {
                    std::string ip(ipbuf);
                    if (!seen.insert(ip).second) continue;
                    std::string tag;
                    bool is_lan = false;
                    classify_ipv4(ip, tag, is_lan);
                    out.push_back(NetAdapter{ip + "  [" + tag + "]", ip, is_lan});
                }
            }
            freeaddrinfo(res);
        }
    }
#endif
    if (out.empty()) {
        out.push_back(NetAdapter{"127.0.0.1  [Loopback]", "127.0.0.1", false});
    }
    // Sort RFC1918 LAN addresses first, then VPN/CGNAT, then Link-Local/Loopback.
    std::stable_sort(out.begin(), out.end(), [](const NetAdapter& a, const NetAdapter& b) {
        if (a.is_lan != b.is_lan) return a.is_lan;
        auto rank = [](const NetAdapter& x) {
            if (x.is_lan) return 0;
            if (x.label.find("VPN") != std::string::npos) return 1;
            if (x.label.find("Adapter") != std::string::npos) return 2;
            if (x.label.find("Link-Local") != std::string::npos) return 3;
            return 4;
        };
        return rank(a) < rank(b);
    });
    return out;
}

std::vector<std::string> list_local_ipv4s() {
    std::vector<std::string> ips;
    for (const auto& a : list_local_adapters()) ips.push_back(a.ipv4);
    return ips;
}

// ==================== LAN UDP DISCOVERY ====================

LanDiscovery::~LanDiscovery() {
    stop();
}

void LanDiscovery::set_announce(bool enabled, std::uint16_t listen_port) {
    announce_port_.store(listen_port, std::memory_order_relaxed);
    announce_.store(enabled, std::memory_order_release);
}

void LanDiscovery::start(const std::string& display_name) {
#ifdef _WIN32
    stop();
    ensure_wsa();

    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;

    BOOL reuse = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    BOOL bcast = TRUE;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    DWORD timeout_ms = 250;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = INADDR_ANY;
    bind_addr.sin_port = htons(kDiscoveryPort);
    if (bind(s, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR) {
        closesocket(s);
        return;
    }

    sock_ = static_cast<std::uintptr_t>(s);
    stop_flag_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);

    std::string safe_name = display_name;
    for (char& ch : safe_name) if (ch == '|' || ch == '\r' || ch == '\n') ch = ' ';
    if (safe_name.empty()) safe_name = "HazardBytes-PC";

    worker_ = std::thread([this, safe_name]() {
        SOCKET udp = static_cast<SOCKET>(sock_);
        std::uint64_t next_bcast = 0;
        char buf[512];

        while (!stop_flag_.load(std::memory_order_relaxed)) {
            const std::uint64_t t = now_ms();
            if (announce_.load(std::memory_order_acquire) && t >= next_bcast) {
                next_bcast = t + 2000;
                const std::string msg = "HBD_PEER|" + safe_name + "|" +
                                        std::to_string(announce_port_.load(std::memory_order_relaxed));
                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_port = htons(kDiscoveryPort);
                dst.sin_addr.s_addr = INADDR_BROADCAST;
                sendto(udp, msg.data(), static_cast<int>(msg.size()), 0,
                       reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
            }

            sockaddr_in from{};
            int flen = sizeof(from);
            const int got = recvfrom(udp, buf, sizeof(buf) - 1, 0,
                                     reinterpret_cast<sockaddr*>(&from), &flen);
            if (got > 9) {
                buf[got] = '\0';
                std::string_view sv(buf, static_cast<std::size_t>(got));
                if (sv.substr(0, 9) == "HBD_PEER|") {
                    const std::size_t sep = sv.find('|', 9);
                    if (sep != std::string_view::npos) {
                        std::string pname(sv.substr(9, sep - 9));
                        std::uint16_t pport = kDefaultPort;
                        try {
                            const int pv = std::stoi(std::string(sv.substr(sep + 1)));
                            if (pv > 0 && pv <= 65535) pport = static_cast<std::uint16_t>(pv);
                        } catch (...) {}

                        char ipbuf[64]{};
                        if (inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf))) {
                            const std::string pip(ipbuf);
                            const std::uint64_t seen_t = now_ms();
                            std::lock_guard<std::mutex> lock(mutex_);
                            bool found = false;
                            for (auto& p : peers_) {
                                if (p.ip == pip && p.port == pport) {
                                    p.name = pname;
                                    p.last_seen_ms = seen_t;
                                    found = true;
                                    break;
                                }
                            }
                            if (!found) {
                                peers_.push_back(DiscoveredPeer{pname, pip, pport, seen_t});
                            }
                        }
                    }
                }
            }

            // Expire peers silent for > 8s
            const std::uint64_t cur = now_ms();
            std::lock_guard<std::mutex> lock(mutex_);
            peers_.erase(std::remove_if(peers_.begin(), peers_.end(),
                                        [cur](const DiscoveredPeer& p) { return cur > p.last_seen_ms + 8000; }),
                         peers_.end());
        }
        running_.store(false, std::memory_order_release);
    });
#else
    (void)display_name;
#endif
}

void LanDiscovery::stop() {
    stop_flag_.store(true, std::memory_order_relaxed);
#ifdef _WIN32
    if (sock_ != ~std::uintptr_t{0}) {
        closesocket(static_cast<SOCKET>(sock_));
        sock_ = ~std::uintptr_t{0};
    }
#endif
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_release);
}

std::vector<DiscoveredPeer> LanDiscovery::peers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return peers_;
}

// ==================== TCP DROP SERVER ====================

DropServer::~DropServer() {
    stop();
}

bool DropServer::start(std::uint16_t port,
                       const std::string& pin,
                       const std::filesystem::path& save_dir,
                       std::string* error_out,
                       bool skip_existing) {
#ifdef _WIN32
    stop();
    ensure_wsa();

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        if (error_out) *error_out = "Socket creation failed.";
        return false;
    }

    BOOL reuse = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR ||
        listen(ls, 4) == SOCKET_ERROR) {
        closesocket(ls);
        if (error_out) *error_out = "Failed to bind/listen on port " + std::to_string(port);
        return false;
    }

    listen_sock_ = static_cast<std::uintptr_t>(ls);
    stop_flag_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_release);

    const std::string expected_pin_hash = hash_pin(pin);
    worker_ = std::thread([this, expected_pin_hash, save_dir, skip_existing]() {
        SOCKET s_listen = static_cast<SOCKET>(listen_sock_);
        while (!stop_flag_.load(std::memory_order_relaxed)) {
            sockaddr_in peer{};
            int plen = sizeof(peer);
            SOCKET client = accept(s_listen, reinterpret_cast<sockaddr*>(&peer), &plen);
            if (client == INVALID_SOCKET) {
                break;
            }
            char peer_ip[64]{};
            inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));

            std::uint8_t magic[4]{};
            char pin_hex[64]{};
            std::uint8_t type = 0;
            std::uint32_t name_len = 0;
            std::uint64_t payload_sz = 0;
            char expected_sha[64]{};

            bool hdr_ok = recv_all(client, magic, 4) &&
                          std::memcmp(magic, kMagic, 4) == 0 &&
                          recv_all(client, pin_hex, 64) &&
                          recv_all(client, &type, 1) &&
                          recv_u32(client, name_len) && name_len <= 1024;
            if (!hdr_ok) {
                const char e = 'E';
                send_all(client, &e, 1);
                closesocket(client);
                continue;
            }

            if (std::string_view(pin_hex, 64) != expected_pin_hash) {
                const char p = 'P';
                send_all(client, &p, 1);
                closesocket(client);
                continue;
            }

            std::string name(name_len, '\0');
            if ((name_len > 0 && !recv_all(client, name.data(), name_len)) ||
                !recv_u64(client, payload_sz) ||
                !recv_all(client, expected_sha, 64)) {
                const char e = 'E';
                send_all(client, &e, 1);
                closesocket(client);
                continue;
            }

            if (type == kTypeText && payload_sz <= 16u * 1024u * 1024u) {
                std::string text(static_cast<std::size_t>(payload_sz), '\0');
                const bool got = (payload_sz == 0) || recv_all(client, text.data(), static_cast<std::size_t>(payload_sz));
                const std::string actual_sha = hb::sha256_bytes_hex(
                    reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
                if (got && actual_sha == std::string_view(expected_sha, 64)) {
                    const char ok = 'O';
                    send_all(client, &ok, 1);
                    std::lock_guard<std::mutex> lock(items_mutex_);
                    items_.push_back(ReceivedItem{false, false, std::move(text), {}, payload_sz, true, peer_ip});
                } else {
                    const char h = 'H';
                    send_all(client, &h, 1);
                }
            } else if (type == kTypeFile) {
                std::error_code ec;
                std::filesystem::create_directories(save_dir, ec);
                const std::string safe_name = sanitize_filename(name);
                const auto dest = save_dir / safe_name;

                // Drain bytes into part file or verify skip_existing after checking existing hash
                bool already_identical = false;
                if (skip_existing && std::filesystem::is_regular_file(dest, ec) && !ec) {
                    const auto existing_sz = std::filesystem::file_size(dest, ec);
                    if (!ec && existing_sz == payload_sz &&
                        hb::sha256_file_hex(dest) == std::string_view(expected_sha, 64)) {
                        already_identical = true;
                    }
                }

                std::filesystem::path part = dest;
                part += ".part";

                std::ofstream out;
                if (!already_identical) out.open(part, std::ios::binary | std::ios::trunc);
                std::vector<char> buf(64 * 1024);
                std::uint64_t rem = payload_sz;
                bool io_ok = already_identical || static_cast<bool>(out);
                while (io_ok && rem > 0) {
                    const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(rem, buf.size()));
                    if (!recv_all(client, buf.data(), want)) { io_ok = false; break; }
                    if (!already_identical) {
                        out.write(buf.data(), static_cast<std::streamsize>(want));
                        if (!out) { io_ok = false; break; }
                    }
                    rem -= want;
                }
                if (!already_identical) {
                    out.flush();
                    out.close();
                }

                if (already_identical && io_ok) {
                    const char s_ack = 'S';
                    send_all(client, &s_ack, 1);
                    std::lock_guard<std::mutex> lock(items_mutex_);
                    items_.push_back(ReceivedItem{true, true, safe_name, dest, payload_sz, true, peer_ip});
                } else {
                    const std::string actual_sha = io_ok ? hb::sha256_file_hex(part) : std::string{};
                    if (io_ok && actual_sha == std::string_view(expected_sha, 64)) {
                        std::filesystem::rename(part, dest, ec);
                        if (ec) {
                            std::filesystem::remove(dest, ec);
                            ec.clear();
                            std::filesystem::rename(part, dest, ec);
                        }
                        const char ok = 'O';
                        send_all(client, &ok, 1);
                        std::lock_guard<std::mutex> lock(items_mutex_);
                        items_.push_back(ReceivedItem{true, false, safe_name, dest, payload_sz, true, peer_ip});
                    } else {
                        std::filesystem::remove(part, ec);
                        const char h = 'H';
                        send_all(client, &h, 1);
                    }
                }
            }
            closesocket(client);
        }
        running_.store(false, std::memory_order_release);
    });
    return true;
#else
    (void)port; (void)pin; (void)save_dir; (void)skip_existing;
    if (error_out) *error_out = "WinSock2 LAN server is Windows-only.";
    return false;
#endif
}

void DropServer::stop() {
    stop_flag_.store(true, std::memory_order_relaxed);
#ifdef _WIN32
    if (listen_sock_ != ~std::uintptr_t{0}) {
        closesocket(static_cast<SOCKET>(listen_sock_));
        listen_sock_ = ~std::uintptr_t{0};
    }
#endif
    if (worker_.joinable()) worker_.join();
    running_.store(false, std::memory_order_release);
}

std::vector<ReceivedItem> DropServer::received_items() const {
    std::lock_guard<std::mutex> lock(items_mutex_);
    return items_;
}

DropTransferResult send_file(const std::string& host,
                             std::uint16_t port,
                             const std::string& pin,
                             const std::filesystem::path& file_path,
                             DropProgress* progress) {
#ifdef _WIN32
    std::error_code ec;
    const auto sz = std::filesystem::file_size(file_path, ec);
    if (ec) return {false, 0, 0, 0, "File not found or unreadable."};
    if (progress) {
        if (progress->bytes_total.load(std::memory_order_relaxed) == 0) {
            progress->bytes_total.store(sz, std::memory_order_relaxed);
        }
        if (progress->files_total.load(std::memory_order_relaxed) == 0) {
            progress->files_total.store(1, std::memory_order_relaxed);
        }
    }
    const std::string sha = hb::sha256_file_hex(file_path, progress ? &progress->cancel : nullptr);
    if (sha.empty()) return {false, 0, 0, 0, "Failed hashing file or cancelled."};

    bool skipped = false;
    auto res = send_payload(host, port, pin, kTypeFile, file_path.filename().string(), sz, sha,
                            [&](SOCKET s) {
                                std::ifstream in(file_path, std::ios::binary);
                                if (!in) return false;
                                std::vector<char> buf(64 * 1024);
                                while (in) {
                                    if (progress && progress->cancel.load(std::memory_order_relaxed)) {
                                        return false;
                                    }
                                    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                                    const std::streamsize got = in.gcount();
                                    if (got > 0) {
                                        if (!send_all(s, buf.data(), static_cast<std::size_t>(got))) return false;
                                        if (progress) {
                                            progress->bytes_done.fetch_add(static_cast<std::uint64_t>(got), std::memory_order_relaxed);
                                        }
                                    }
                                }
                                return true;
                            },
                            &skipped);
    if (res.ok && progress) {
        progress->files_done.fetch_add(1, std::memory_order_relaxed);
    }
    return res;
#else
    (void)host; (void)port; (void)pin; (void)file_path; (void)progress;
    return {false, 0, 0, 0, "Windows-only."};
#endif
}

DropTransferResult send_batch(const std::string& host,
                              std::uint16_t port,
                              const std::string& pin,
                              const std::vector<std::filesystem::path>& paths,
                              DropProgress* progress) {
    DropTransferResult total{};
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (const auto& p : paths) {
        if (std::filesystem::is_regular_file(p, ec)) {
            files.push_back(p);
        } else if (std::filesystem::is_directory(p, ec)) {
            for (auto it = std::filesystem::recursive_directory_iterator(
                     p, std::filesystem::directory_options::skip_permission_denied, ec);
                 it != std::filesystem::recursive_directory_iterator(); ++it) {
                if (it->is_regular_file(ec)) files.push_back(it->path());
            }
        }
    }
    if (files.empty()) {
        total.error = "No files found to send.";
        return total;
    }

    std::uint64_t sum_bytes = 0;
    for (const auto& f : files) {
        const auto sz = std::filesystem::file_size(f, ec);
        if (!ec) sum_bytes += sz;
    }
    if (progress) {
        progress->reset();
        progress->bytes_total.store(sum_bytes, std::memory_order_relaxed);
        progress->files_total.store(static_cast<int>(files.size()), std::memory_order_relaxed);
    }

    total.ok = true;
    for (const auto& f : files) {
        if (progress && progress->cancel.load(std::memory_order_relaxed)) {
            total.ok = false;
            total.error = "Transfer cancelled.";
            break;
        }
        const auto r = send_file(host, port, pin, f, progress);
        if (!r.ok) {
            total.ok = false;
            total.error = f.filename().string() + ": " + r.error;
            break;
        }
        total.bytes_sent += r.bytes_sent;
        total.files_sent += r.files_sent;
        total.files_skipped += r.files_skipped;
    }
    return total;
}

DropTransferResult send_text(const std::string& host,
                             std::uint16_t port,
                             const std::string& pin,
                             const std::string& text) {
#ifdef _WIN32
    const std::string sha = hb::sha256_bytes_hex(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    return send_payload(host, port, pin, kTypeText, "text", text.size(), sha,
                        [&](SOCKET s) {
                            return text.empty() || send_all(s, text.data(), text.size());
                        });
#else
    (void)host; (void)port; (void)pin; (void)text;
    return {false, 0, 0, 0, "Windows-only."};
#endif
}

} // namespace hb::drop
