#include "hb/drop/drop.hpp"
#include "hb/hash.hpp"
#include "hb/image_io.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <limits>
#include <sstream>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <bcrypt.h>
#endif

namespace hb::drop {
namespace {

constexpr std::uint8_t kMagicV1[4] = {'H', 'B', 'D', '1'};
constexpr std::uint8_t kMagicV2[4] = {'H', 'B', 'D', '2'};
constexpr std::uint8_t kMagicV3[4] = {'H', 'B', 'D', '3'}; // AES-256-GCM encrypted + resume
constexpr std::uint8_t kTypeFile = 1;
constexpr std::uint8_t kTypeText = 2;
constexpr std::uint64_t kSkipOffsetSentinel = std::numeric_limits<std::uint64_t>::max();

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::string hash_pin(const std::string& pin) {
    return hb::sha256_bytes_hex(reinterpret_cast<const std::uint8_t*>(pin.data()), pin.size());
}

#ifdef _WIN32
int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return 0;
}

std::array<std::uint8_t, 32> derive_gcm_key(const std::string& pin, const std::uint8_t salt[16]) {
    std::string material = "HBDROP_KEY|" + pin + "|";
    material.append(reinterpret_cast<const char*>(salt), 16);
    const std::string hex = hb::sha256_bytes_hex(
        reinterpret_cast<const std::uint8_t*>(material.data()), material.size());
    std::array<std::uint8_t, 32> key{};
    for (std::size_t i = 0; i < 32 && i * 2 + 1 < hex.size(); ++i) {
        key[i] = static_cast<std::uint8_t>((hex_nibble(hex[i * 2]) << 4) | hex_nibble(hex[i * 2 + 1]));
    }
    return key;
}

bool random_bytes_os(std::uint8_t* dst, std::size_t len) {
    return BCryptGenRandom(nullptr, dst, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

bool aes256_gcm_crypt(bool encrypt,
                      const std::array<std::uint8_t, 32>& key32,
                      const std::uint8_t iv12[12],
                      const std::uint8_t* in_data,
                      std::size_t len,
                      std::uint8_t* out_data,
                      std::uint8_t tag16[16]) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
    bool ok = false;
    if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                          reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                          sizeof(BCRYPT_CHAIN_MODE_GCM), 0) == 0) {
        DWORD obj_len = 0, cb_res = 0;
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                              sizeof(obj_len), &cb_res, 0) == 0 && obj_len > 0) {
            std::vector<UCHAR> key_obj(obj_len);
            BCRYPT_KEY_HANDLE hKey = nullptr;
            if (BCryptGenerateSymmetricKey(hAlg, &hKey, key_obj.data(), obj_len,
                                           const_cast<PUCHAR>(key32.data()), 32, 0) == 0) {
                BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
                BCRYPT_INIT_AUTH_MODE_INFO(info);
                info.pbNonce = const_cast<PUCHAR>(iv12);
                info.cbNonce = 12;
                info.pbTag = tag16;
                info.cbTag = 16;
                ULONG out_sz = 0;
                NTSTATUS st = encrypt
                                  ? BCryptEncrypt(hKey, const_cast<PUCHAR>(in_data), static_cast<ULONG>(len),
                                                  &info, nullptr, 0, out_data, static_cast<ULONG>(len), &out_sz, 0)
                                  : BCryptDecrypt(hKey, const_cast<PUCHAR>(in_data), static_cast<ULONG>(len),
                                                  &info, nullptr, 0, out_data, static_cast<ULONG>(len), &out_sz, 0);
                ok = (st == 0 && out_sz == static_cast<ULONG>(len));
                BCryptDestroyKey(hKey);
            }
        }
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}
#endif

bool classify_ipv4(const std::string& ip, std::string& tag, bool& is_lan) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (std::sscanf(ip.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) != 4) {
        tag = "Other";
        is_lan = false;
        return false;
    }
    if (a == 127) { tag = "Loopback"; is_lan = false; return true; }
    if (a == 192 && b == 168) { tag = "LAN"; is_lan = true; return true; }
    if (a == 10) { tag = "LAN"; is_lan = true; return true; }
    if (a == 172 && b >= 16 && b <= 31) { tag = "LAN"; is_lan = true; return true; }
    if (a == 100 && b >= 64 && b <= 127) { tag = "VPN / CGNAT"; is_lan = false; return true; }
    if (a == 169 && b == 254) { tag = "Link-Local"; is_lan = false; return true; }
    tag = "Adapter";
    is_lan = false;
    return true;
}

// ==================== PURE C++ QR ENCODER (ISO/IEC 18004, Byte, ECC-L, V1-V4) ====================

std::uint8_t gf_mul(std::uint8_t a, std::uint8_t b) {
    std::uint8_t res = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) res ^= a;
        const bool hi = (a & 0x80u) != 0;
        a = static_cast<std::uint8_t>(a << 1);
        if (hi) a ^= 0x1Du;
        b >>= 1;
    }
    return res;
}

std::vector<std::uint8_t> rs_compute_ecc(const std::vector<std::uint8_t>& data, int ecc_len) {
    std::vector<std::uint8_t> gen(static_cast<std::size_t>(ecc_len), 0);
    gen[static_cast<std::size_t>(ecc_len - 1)] = 1;
    std::uint8_t root = 1;
    for (int i = 0; i < ecc_len; ++i) {
        for (int j = 0; j < ecc_len; ++j) {
            gen[static_cast<std::size_t>(j)] = gf_mul(gen[static_cast<std::size_t>(j)], root);
            if (j + 1 < ecc_len) {
                gen[static_cast<std::size_t>(j)] ^= gen[static_cast<std::size_t>(j + 1)];
            }
        }
        root = gf_mul(root, 0x02u);
    }

    std::vector<std::uint8_t> rem(static_cast<std::size_t>(ecc_len), 0);
    for (std::uint8_t b : data) {
        const std::uint8_t factor = static_cast<std::uint8_t>(b ^ rem[0]);
        std::rotate(rem.begin(), rem.begin() + 1, rem.end());
        rem[static_cast<std::size_t>(ecc_len - 1)] = 0;
        for (int j = 0; j < ecc_len; ++j) {
            rem[static_cast<std::size_t>(j)] ^= gf_mul(gen[static_cast<std::size_t>(j)], factor);
        }
    }
    return rem;
}

struct QrVersionSpec {
    int version;
    int size;
    int data_cw;
    int ecc_cw;
    int align_pos; // 0 if none
};

constexpr QrVersionSpec kQrSpecs[] = {
    {1, 21, 19,  7,  0},
    {2, 25, 34, 10, 18},
    {3, 29, 55, 15, 22},
    {4, 33, 80, 20, 26},
};

void qr_set(QrMatrix& m, std::vector<std::uint8_t>& reserved, int x, int y, bool dark, bool is_func = true) {
    if (x < 0 || y < 0 || x >= m.size || y >= m.size) return;
    const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(m.size) + static_cast<std::size_t>(x);
    if (idx >= m.modules.size() || idx >= reserved.size()) return;
    m.modules[idx] = dark ? 1u : 0u;
    if (is_func) reserved[idx] = 1u;
}

void qr_draw_finder(QrMatrix& m, std::vector<std::uint8_t>& res, int cx, int cy) {
    for (int dy = -4; dy <= 4; ++dy) {
        for (int dx = -4; dx <= 4; ++dx) {
            const int x = cx + dx;
            const int y = cy + dy;
            if (x < 0 || y < 0 || x >= m.size || y >= m.size) continue;
            const int dist = std::max(std::abs(dx), std::abs(dy));
            const bool dark = (dist != 2 && dist != 4);
            qr_set(m, res, x, y, dark, true);
        }
    }
}

void qr_draw_alignment(QrMatrix& m, std::vector<std::uint8_t>& res, int cx, int cy) {
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            const int dist = std::max(std::abs(dx), std::abs(dy));
            qr_set(m, res, cx + dx, cy + dy, dist != 1, true);
        }
    }
}

void qr_draw_format_bits(QrMatrix& m, std::vector<std::uint8_t>& res, int mask_id) {
    // ECC Level L = 01 (bits 4..3), mask_id = 0..7 (bits 2..0)
    const int data = (0b01 << 3) | (mask_id & 7);
    int rem = data;
    for (int i = 0; i < 10; ++i) rem = (rem << 1) ^ (((rem >> 9) & 1) * 0x537);
    const int bits = ((data << 10) | rem) ^ 0x5412;

    for (int i = 0; i <= 5; ++i) qr_set(m, res, 8, i, ((bits >> i) & 1) != 0, true);
    qr_set(m, res, 8, 7, ((bits >> 6) & 1) != 0, true);
    qr_set(m, res, 8, 8, ((bits >> 7) & 1) != 0, true);
    qr_set(m, res, 7, 8, ((bits >> 8) & 1) != 0, true);
    for (int i = 9; i < 15; ++i) qr_set(m, res, 14 - i, 8, ((bits >> i) & 1) != 0, true);

    for (int i = 0; i < 8; ++i) qr_set(m, res, m.size - 1 - i, 8, ((bits >> i) & 1) != 0, true);
    for (int i = 8; i < 15; ++i) qr_set(m, res, 8, m.size - 15 + i, ((bits >> i) & 1) != 0, true);
    qr_set(m, res, 8, m.size - 8, true, true); // dark module
}

int qr_mask_fn(int mask, int r, int c) {
    switch (mask) {
    case 0: return ((r + c) & 1) == 0;
    case 1: return (r & 1) == 0;
    case 2: return (c % 3) == 0;
    case 3: return ((r + c) % 3) == 0;
    default: return 0;
    }
}

int qr_penalty_score(const QrMatrix& m) {
    int penalty = 0;
    for (int y = 0; y < m.size; ++y) {
        int run = 1;
        for (int x = 1; x < m.size; ++x) {
            if (m.at(x, y) == m.at(x - 1, y)) {
                ++run;
            } else {
                if (run >= 5) penalty += 3 + (run - 5);
                run = 1;
            }
        }
        if (run >= 5) penalty += 3 + (run - 5);
    }
    for (int x = 0; x < m.size; ++x) {
        int run = 1;
        for (int y = 1; y < m.size; ++y) {
            if (m.at(x, y) == m.at(x, y - 1)) {
                ++run;
            } else {
                if (run >= 5) penalty += 3 + (run - 5);
                run = 1;
            }
        }
        if (run >= 5) penalty += 3 + (run - 5);
    }
    for (int y = 0; y + 1 < m.size; ++y) {
        for (int x = 0; x + 1 < m.size; ++x) {
            const bool v = m.at(x, y);
            if (v == m.at(x + 1, y) && v == m.at(x, y + 1) && v == m.at(x + 1, y + 1)) {
                penalty += 3;
            }
        }
    }
    return penalty;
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

std::string read_small_text(const std::filesystem::path& p) {
    std::ifstream in(p);
    std::string s;
    if (in) std::getline(in, s);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

void write_small_text(const std::filesystem::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::trunc);
    if (out) out << s;
}

DropTransferResult send_payload_v1(const std::string& host,
                                   std::uint16_t port,
                                   const std::string& pin,
                                   std::uint8_t type,
                                   const std::string& name,
                                   std::uint64_t payload_size,
                                   const std::string& payload_sha256,
                                   const std::function<bool(SOCKET)>& writer) {
    DropTransferResult res{};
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
    const bool ok = send_all(sock, kMagicV1, 4) &&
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

QrMatrix generate_qr_code(std::string_view text) {
    QrMatrix empty{};
    // Select smallest version (1..4) that holds 4-bit mode + 8-bit len + payload + terminator
    const QrVersionSpec* spec = nullptr;
    for (const auto& s : kQrSpecs) {
        const std::size_t max_bytes = static_cast<std::size_t>(s.data_cw - 2);
        if (text.size() <= max_bytes) {
            spec = &s;
            break;
        }
    }
    if (!spec) {
        // Clamp to V4 max length cleanly rather than returning empty
        spec = &kQrSpecs[3];
        text = text.substr(0, static_cast<std::size_t>(spec->data_cw - 2));
    }

    // Build bitstream: Byte mode (0100), 8-bit count, payload bytes, terminator, pad bytes
    std::vector<std::uint8_t> bits;
    auto push_bits = [&](std::uint32_t val, int count) {
        for (int i = count - 1; i >= 0; --i) {
            bits.push_back(static_cast<std::uint8_t>((val >> i) & 1u));
        }
    };
    push_bits(0b0100u, 4);
    push_bits(static_cast<std::uint32_t>(text.size()), 8);
    for (unsigned char ch : text) push_bits(ch, 8);

    const std::size_t data_bits = static_cast<std::size_t>(spec->data_cw) * 8u;
    const std::size_t term = std::min<std::size_t>(4u, data_bits - bits.size());
    for (std::size_t i = 0; i < term; ++i) bits.push_back(0);
    while ((bits.size() & 7u) != 0) bits.push_back(0);

    std::vector<std::uint8_t> codewords;
    codewords.reserve(static_cast<std::size_t>(spec->data_cw + spec->ecc_cw));
    for (std::size_t i = 0; i < bits.size(); i += 8) {
        std::uint8_t b = 0;
        for (int k = 0; k < 8; ++k) b = static_cast<std::uint8_t>((b << 1) | bits[i + static_cast<std::size_t>(k)]);
        codewords.push_back(b);
    }
    static constexpr std::uint8_t kPad[2] = {0xECu, 0x11u};
    int pad_idx = 0;
    while (static_cast<int>(codewords.size()) < spec->data_cw) {
        codewords.push_back(kPad[pad_idx & 1]);
        ++pad_idx;
    }

    const auto ecc = rs_compute_ecc(codewords, spec->ecc_cw);
    codewords.insert(codewords.end(), ecc.begin(), ecc.end());

    // Base matrix with function patterns
    QrMatrix base{};
    base.size = spec->size;
    base.modules.assign(static_cast<std::size_t>(spec->size * spec->size), 0u);
    std::vector<std::uint8_t> reserved(base.modules.size(), 0u);

    qr_draw_finder(base, reserved, 3, 3);
    qr_draw_finder(base, reserved, spec->size - 4, 3);
    qr_draw_finder(base, reserved, 3, spec->size - 4);

    for (int i = 8; i < spec->size - 8; ++i) {
        const bool dark = (i % 2) == 0;
        qr_set(base, reserved, i, 6, dark, true);
        qr_set(base, reserved, 6, i, dark, true);
    }
    if (spec->align_pos > 0) {
        qr_draw_alignment(base, reserved, spec->align_pos, spec->align_pos);
    }

    // Reserve format info strips
    qr_draw_format_bits(base, reserved, 0);

    // Place data bits in zig-zag columns
    std::size_t bit_idx = 0;
    const std::size_t total_bits = codewords.size() * 8u;
    int dir = -1;
    for (int right = spec->size - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int step = 0; step < spec->size; ++step) {
            const int y = (dir < 0) ? (spec->size - 1 - step) : step;
            for (int dx = 0; dx < 2; ++dx) {
                const int x = right - dx;
                const auto idx = static_cast<std::size_t>(y * spec->size + x);
                if (reserved[idx]) continue;
                bool dark = false;
                if (bit_idx < total_bits) {
                    const std::uint8_t cw = codewords[bit_idx / 8u];
                    dark = ((cw >> (7 - (bit_idx & 7u))) & 1u) != 0;
                    ++bit_idx;
                }
                base.modules[idx] = dark ? 1u : 0u;
            }
        }
        dir = -dir;
    }

    // Pick best mask among 0..3
    QrMatrix best{};
    int best_score = std::numeric_limits<int>::max();
    for (int mask = 0; mask < 4; ++mask) {
        QrMatrix cand = base;
        std::vector<std::uint8_t> tmp_res = reserved;
        for (int y = 0; y < cand.size; ++y) {
            for (int x = 0; x < cand.size; ++x) {
                const auto idx = static_cast<std::size_t>(y * cand.size + x);
                if (!reserved[idx] && qr_mask_fn(mask, y, x)) {
                    cand.modules[idx] ^= 1u;
                }
            }
        }
        qr_draw_format_bits(cand, tmp_res, mask);
        const int score = qr_penalty_score(cand);
        if (score < best_score) {
            best_score = score;
            best = std::move(cand);
        }
    }
    return best;
}

bool read_clipboard_image_rgba(int& out_width, int& out_height, std::vector<std::uint8_t>& out_rgba) {
    out_width = 0;
    out_height = 0;
    out_rgba.clear();
#ifdef _WIN32
    if (!IsClipboardFormatAvailable(CF_DIB)) return false;
    if (!OpenClipboard(nullptr)) return false;
    HANDLE h = GetClipboardData(CF_DIB);
    if (!h) {
        CloseClipboard();
        return false;
    }
    const auto* bi = static_cast<const BITMAPINFOHEADER*>(GlobalLock(h));
    if (!bi || bi->biSize < sizeof(BITMAPINFOHEADER)) {
        if (bi) GlobalUnlock(h);
        CloseClipboard();
        return false;
    }

    const int w = bi->biWidth;
    const bool top_down = bi->biHeight < 0;
    const int abs_h = top_down ? -bi->biHeight : bi->biHeight;
    const int bpp = bi->biBitCount;
    bool ok = false;
    if (w > 0 && abs_h > 0 && w <= 8192 && abs_h <= 8192 &&
        (bi->biCompression == BI_RGB || bi->biCompression == BI_BITFIELDS) &&
        (bpp == 24 || bpp == 32)) {
        std::size_t offset = bi->biSize;
        if (bi->biCompression == BI_BITFIELDS) offset += 12u;
        const auto* base = reinterpret_cast<const std::uint8_t*>(bi) + offset;
        const std::size_t stride = ((static_cast<std::size_t>(w) * static_cast<std::size_t>(bpp) + 31u) / 32u) * 4u;
        out_rgba.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(abs_h) * 4u);
        for (int y = 0; y < abs_h; ++y) {
            const int src_y = top_down ? y : (abs_h - 1 - y);
            const auto* src = base + static_cast<std::size_t>(src_y) * stride;
            auto* dst = out_rgba.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u;
            for (int x = 0; x < w; ++x) {
                if (bpp == 32) {
                    dst[x * 4 + 0] = src[x * 4 + 2];
                    dst[x * 4 + 1] = src[x * 4 + 1];
                    dst[x * 4 + 2] = src[x * 4 + 0];
                    dst[x * 4 + 3] = 255u;
                } else {
                    dst[x * 4 + 0] = src[x * 3 + 2];
                    dst[x * 4 + 1] = src[x * 3 + 1];
                    dst[x * 4 + 2] = src[x * 3 + 0];
                    dst[x * 4 + 3] = 255u;
                }
            }
        }
        out_width = w;
        out_height = abs_h;
        ok = true;
    }

    GlobalUnlock(h);
    CloseClipboard();
    return ok;
#else
    return false;
#endif
}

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

LanDiscovery::~LanDiscovery() { stop(); }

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

// ==================== TCP DROP SERVER (HBD1 + HBD2 resume) ====================

DropServer::~DropServer() { stop(); }

bool DropServer::start(std::uint16_t port,
                       const std::string& pin,
                       const std::filesystem::path& save_dir,
                       std::string* error_out,
                       bool skip_existing,
                       ConflictPolicy conflict_policy) {
#ifdef _WIN32
    stop();
    ensure_wsa();

    if (skip_existing && conflict_policy == ConflictPolicy::Overwrite) {
        conflict_policy = ConflictPolicy::SkipIdentical;
    }
    const bool allow_skip = skip_existing || (conflict_policy == ConflictPolicy::SkipIdentical);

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
    rx_progress_.reset();

    const std::string expected_pin_hash = hash_pin(pin);
    worker_ = std::thread([this, pin, expected_pin_hash, save_dir, allow_skip, conflict_policy]() {
        SOCKET s_listen = static_cast<SOCKET>(listen_sock_);
        while (!stop_flag_.load(std::memory_order_relaxed)) {
            sockaddr_in peer{};
            int plen = sizeof(peer);
            SOCKET client = accept(s_listen, reinterpret_cast<sockaddr*>(&peer), &plen);
            if (client == INVALID_SOCKET) break;

            char peer_ip[64]{};
            inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));

            std::uint8_t magic[4]{};
            std::uint8_t salt[16]{};
            char pin_hex[64]{};
            std::uint8_t type = 0;
            std::uint32_t name_len = 0;
            std::uint64_t payload_sz = 0;
            char expected_sha[64]{};

            if (!recv_all(client, magic, 4)) {
                closesocket(client);
                continue;
            }
            const bool is_v1 = (std::memcmp(magic, kMagicV1, 4) == 0);
            const bool is_v2 = (std::memcmp(magic, kMagicV2, 4) == 0);
            const bool is_v3 = (std::memcmp(magic, kMagicV3, 4) == 0);
            const bool has_resume = (is_v2 || is_v3);
            if (is_v3 && !recv_all(client, salt, 16)) {
                closesocket(client);
                continue;
            }
            const std::array<std::uint8_t, 32> gcm_key = is_v3 ? derive_gcm_key(pin, salt) : std::array<std::uint8_t, 32>{};

            bool hdr_ok = (is_v1 || is_v2 || is_v3) &&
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

            const std::string exp_sha_str(expected_sha, 64);

            auto recv_chunk_v3 = [&](std::vector<char>& plain_out, std::size_t max_rem) -> bool {
                std::uint32_t clen = 0;
                std::uint8_t iv[12]{};
                std::uint8_t tag[16]{};
                if (!recv_u32(client, clen) || clen > 65536 || clen > max_rem) return false;
                if (!recv_all(client, iv, 12) || !recv_all(client, tag, 16)) return false;
                std::vector<std::uint8_t> cipher(clen);
                if (clen > 0 && !recv_all(client, cipher.data(), clen)) return false;
                plain_out.resize(clen);
                if (clen > 0 && !aes256_gcm_crypt(false, gcm_key, iv, cipher.data(), clen,
                                                  reinterpret_cast<std::uint8_t*>(plain_out.data()), tag)) {
                    return false;
                }
                return true;
            };

            if (type == kTypeText && payload_sz <= 16u * 1024u * 1024u) {
                std::string text;
                text.reserve(static_cast<std::size_t>(payload_sz));
                bool got = true;
                if (is_v3) {
                    std::uint64_t rem = payload_sz;
                    std::vector<char> chunk;
                    while (rem > 0) {
                        if (!recv_chunk_v3(chunk, static_cast<std::size_t>(rem))) { got = false; break; }
                        text.append(chunk.data(), chunk.size());
                        rem -= chunk.size();
                    }
                } else {
                    text.resize(static_cast<std::size_t>(payload_sz));
                    got = (payload_sz == 0) || recv_all(client, text.data(), static_cast<std::size_t>(payload_sz));
                }
                const std::string actual_sha = hb::sha256_bytes_hex(
                    reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
                if (got && actual_sha == exp_sha_str) {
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
                std::string safe_name = sanitize_filename(name);
                std::filesystem::path dest = save_dir / safe_name;

                bool already_identical = false;
                if (allow_skip && std::filesystem::is_regular_file(dest, ec) && !ec) {
                    const auto existing_sz = std::filesystem::file_size(dest, ec);
                    if (!ec && existing_sz == payload_sz && hb::sha256_file_hex(dest) == exp_sha_str) {
                        already_identical = true;
                    }
                }
                if (!already_identical && conflict_policy == ConflictPolicy::AutoRename &&
                    std::filesystem::exists(dest, ec) && !ec) {
                    const std::string stem = std::filesystem::path(safe_name).stem().string();
                    const std::string ext = std::filesystem::path(safe_name).extension().string();
                    for (int n = 1; n < 10000; ++n) {
                        const std::string cand = stem + " (" + std::to_string(n) + ")" + ext;
                        if (!std::filesystem::exists(save_dir / cand, ec)) {
                            safe_name = cand;
                            dest = save_dir / safe_name;
                            break;
                        }
                    }
                }

                std::filesystem::path part = dest;
                part += ".part";
                std::filesystem::path part_sha = dest;
                part_sha += ".part.sha";

                std::uint64_t resume_off = 0;
                if (has_resume) {
                    if (already_identical) {
                        send_u64(client, kSkipOffsetSentinel);
                        const char s_ack = 'S';
                        send_all(client, &s_ack, 1);
                        std::lock_guard<std::mutex> lock(items_mutex_);
                        items_.push_back(ReceivedItem{true, true, safe_name, dest, payload_sz, true, peer_ip});
                        closesocket(client);
                        continue;
                    }
                    if (std::filesystem::is_regular_file(part, ec) && !ec) {
                        const auto psz = std::filesystem::file_size(part, ec);
                        const bool sha_matches = !std::filesystem::exists(part_sha, ec) ||
                                                 read_small_text(part_sha) == exp_sha_str;
                        if (!ec && psz > 0 && psz < payload_sz && sha_matches) {
                            resume_off = psz;
                        }
                    }
                    if (!send_u64(client, resume_off)) {
                        closesocket(client);
                        continue;
                    }
                    write_small_text(part_sha, exp_sha_str);
                }

                {
                    std::lock_guard<std::mutex> lock(items_mutex_);
                    active_rx_name_ = safe_name;
                }
                rx_progress_.reset();
                rx_progress_.bytes_total.store(payload_sz, std::memory_order_relaxed);
                rx_progress_.bytes_done.store(resume_off, std::memory_order_relaxed);

                std::ofstream out;
                if (!already_identical) {
                    const auto mode = (has_resume && resume_off > 0)
                                          ? (std::ios::binary | std::ios::app)
                                          : (std::ios::binary | std::ios::trunc);
                    out.open(part, mode);
                }
                std::vector<char> buf(64 * 1024);
                std::uint64_t rem = payload_sz - (has_resume ? resume_off : 0);
                bool io_ok = already_identical || static_cast<bool>(out);
                while (io_ok && rem > 0) {
                    if (is_v3) {
                        if (!recv_chunk_v3(buf, static_cast<std::size_t>(rem))) { io_ok = false; break; }
                        if (!already_identical) {
                            out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
                            if (!out) { io_ok = false; break; }
                        }
                        rem -= buf.size();
                        rx_progress_.bytes_done.fetch_add(buf.size(), std::memory_order_relaxed);
                    } else {
                        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(rem, buf.size()));
                        if (!recv_all(client, buf.data(), want)) { io_ok = false; break; }
                        if (!already_identical) {
                            out.write(buf.data(), static_cast<std::streamsize>(want));
                            if (!out) { io_ok = false; break; }
                        }
                        rem -= want;
                        rx_progress_.bytes_done.fetch_add(want, std::memory_order_relaxed);
                    }
                }
                if (!already_identical) {
                    out.flush();
                    out.close();
                }
                {
                    std::lock_guard<std::mutex> lock(items_mutex_);
                    active_rx_name_.clear();
                }
                rx_progress_.bytes_total.store(0, std::memory_order_relaxed);

                if (already_identical && io_ok) {
                    const char s_ack = 'S';
                    send_all(client, &s_ack, 1);
                    std::lock_guard<std::mutex> lock(items_mutex_);
                    items_.push_back(ReceivedItem{true, true, safe_name, dest, payload_sz, true, peer_ip});
                } else {
                    const std::string actual_sha = io_ok ? hb::sha256_file_hex(part) : std::string{};
                    if (io_ok && actual_sha == exp_sha_str) {
                        std::filesystem::rename(part, dest, ec);
                        if (ec) {
                            std::filesystem::remove(dest, ec);
                            ec.clear();
                            std::filesystem::rename(part, dest, ec);
                        }
                        std::filesystem::remove(part_sha, ec);
                        const char ok = 'O';
                        send_all(client, &ok, 1);
                        std::lock_guard<std::mutex> lock(items_mutex_);
                        items_.push_back(ReceivedItem{true, false, safe_name, dest, payload_sz, true, peer_ip});
                    } else if (!io_ok && has_resume) {
                        const char h = 'H';
                        send_all(client, &h, 1);
                    } else {
                        std::filesystem::remove(part, ec);
                        std::filesystem::remove(part_sha, ec);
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
    (void)port; (void)pin; (void)save_dir; (void)skip_existing; (void)conflict_policy;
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

std::string DropServer::active_receive_name() const {
    std::lock_guard<std::mutex> lock(items_mutex_);
    return active_rx_name_;
}

DropTransferResult send_file(const std::string& host,
                             std::uint16_t port,
                             const std::string& pin,
                             const std::filesystem::path& file_path,
                             DropProgress* progress,
                             bool encrypt) {
#ifdef _WIN32
    DropTransferResult res{};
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

    ensure_wsa();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addrs = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &addrs) != 0 || !addrs) {
        return {false, 0, 0, 0, "Unable to resolve host IP."};
    }

    SOCKET sock = socket(addrs->ai_family, addrs->ai_socktype, addrs->ai_protocol);
    if (sock == INVALID_SOCKET) {
        freeaddrinfo(addrs);
        return {false, 0, 0, 0, "Socket creation failed."};
    }

    const int rc = connect(sock, addrs->ai_addr, static_cast<int>(addrs->ai_addrlen));
    freeaddrinfo(addrs);
    if (rc == SOCKET_ERROR) {
        closesocket(sock);
        return {false, 0, 0, 0, "Connection refused (is receiver listening on the same LAN?)."};
    }

    std::uint8_t salt[16]{};
    std::array<std::uint8_t, 32> gcm_key{};
    if (encrypt) {
        if (!random_bytes_os(salt, 16)) { closesocket(sock); return {false, 0, 0, 0, "OS CSPRNG failed."}; }
        gcm_key = derive_gcm_key(pin, salt);
    }

    const std::string pin_hash = hash_pin(pin);
    const std::string fname = file_path.filename().string();
    const bool hdr_ok = send_all(sock, encrypt ? kMagicV3 : kMagicV2, 4) &&
                        (!encrypt || send_all(sock, salt, 16)) &&
                        send_all(sock, pin_hash.data(), 64) &&
                        send_all(sock, &kTypeFile, 1) &&
                        send_u32(sock, static_cast<std::uint32_t>(fname.size())) &&
                        send_all(sock, fname.data(), fname.size()) &&
                        send_u64(sock, sz) &&
                        send_all(sock, sha.data(), 64);

    if (!hdr_ok) {
        closesocket(sock);
        return {false, 0, 0, 0, "Network write failed."};
    }

    std::uint64_t resume_off = 0;
    if (!recv_u64(sock, resume_off)) {
        closesocket(sock);
        return {false, 0, 0, 0, "Receiver rejected header (wrong PIN or older server)."};
    }

    if (resume_off == kSkipOffsetSentinel) {
        std::uint8_t ack = 0;
        recv_all(sock, &ack, 1);
        closesocket(sock);
        if (progress) {
            progress->bytes_done.fetch_add(sz, std::memory_order_relaxed);
            progress->files_done.fetch_add(1, std::memory_order_relaxed);
        }
        return {true, 0, 0, 1, {}};
    }

    if (resume_off > sz) resume_off = 0;
    if (progress && resume_off > 0) {
        progress->bytes_done.fetch_add(resume_off, std::memory_order_relaxed);
    }

    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        closesocket(sock);
        return {false, 0, 0, 0, "Failed opening source file."};
    }
    if (resume_off > 0) in.seekg(static_cast<std::streamoff>(resume_off));

    std::vector<char> buf(64 * 1024);
    std::vector<std::uint8_t> cipher_buf(64 * 1024);
    std::uint64_t sent_this_file = 0;
    const auto t0 = std::chrono::steady_clock::now();
    bool write_ok = true;
    while (in) {
        while (progress && progress->paused.load(std::memory_order_relaxed) &&
               !progress->cancel.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (progress && progress->cancel.load(std::memory_order_relaxed)) {
            write_ok = false;
            break;
        }
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            if (encrypt) {
                std::uint8_t iv[12]{};
                std::uint8_t tag[16]{};
                if (!random_bytes_os(iv, 12) ||
                    !aes256_gcm_crypt(true, gcm_key, iv,
                                      reinterpret_cast<const std::uint8_t*>(buf.data()),
                                      static_cast<std::size_t>(got), cipher_buf.data(), tag) ||
                    !send_u32(sock, static_cast<std::uint32_t>(got)) ||
                    !send_all(sock, iv, 12) ||
                    !send_all(sock, tag, 16) ||
                    !send_all(sock, cipher_buf.data(), static_cast<std::size_t>(got))) {
                    write_ok = false;
                    break;
                }
            } else if (!send_all(sock, buf.data(), static_cast<std::size_t>(got))) {
                write_ok = false;
                break;
            }
            sent_this_file += static_cast<std::uint64_t>(got);
            if (progress) {
                progress->bytes_done.fetch_add(static_cast<std::uint64_t>(got), std::memory_order_relaxed);
                const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (elapsed > 0.005) {
                    progress->bytes_per_sec.store(static_cast<double>(sent_this_file) / elapsed,
                                                  std::memory_order_relaxed);
                }
            }
        }
    }

    std::uint8_t ack = 0;
    if (write_ok && recv_all(sock, &ack, 1)) {
        if (ack == 'O') {
            res.ok = true;
            res.bytes_sent = sent_this_file;
            res.files_sent = 1;
        } else if (ack == 'S') {
            res.ok = true;
            res.files_skipped = 1;
        } else if (ack == 'P') {
            res.error = "Rejected: wrong PIN.";
        } else if (ack == 'H') {
            res.error = "Rejected: integrity/GCM verification failed.";
        } else {
            res.error = "Receiver rejected transfer.";
        }
    } else if (write_ok) {
        res.error = "Receiver closed connection before acknowledging.";
    } else {
        res.error = "Transfer interrupted or cancelled (resumable .part preserved).";
    }

    closesocket(sock);
    if (res.ok && progress) {
        progress->files_done.fetch_add(1, std::memory_order_relaxed);
    }
    return res;
#else
    (void)host; (void)port; (void)pin; (void)file_path; (void)progress; (void)encrypt;
    return {false, 0, 0, 0, "Windows-only."};
#endif
}

DropTransferResult send_batch(const std::string& host,
                              std::uint16_t port,
                              const std::string& pin,
                              const std::vector<std::filesystem::path>& paths,
                              DropProgress* progress,
                              bool encrypt) {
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
        const auto r = send_file(host, port, pin, f, progress, encrypt);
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
                             const std::string& text,
                             bool encrypt) {
#ifdef _WIN32
    const std::string sha = hb::sha256_bytes_hex(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    if (!encrypt) {
        return send_payload_v1(host, port, pin, kTypeText, "text", text.size(), sha,
                               [&](SOCKET s) {
                                   return text.empty() || send_all(s, text.data(), text.size());
                               });
    }
    DropTransferResult res{};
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
    if (sock == INVALID_SOCKET) { freeaddrinfo(addrs); res.error = "Socket creation failed."; return res; }
    const int rc = connect(sock, addrs->ai_addr, static_cast<int>(addrs->ai_addrlen));
    freeaddrinfo(addrs);
    if (rc == SOCKET_ERROR) { closesocket(sock); res.error = "Connection refused."; return res; }

    std::uint8_t salt[16]{};
    if (!random_bytes_os(salt, 16)) { closesocket(sock); res.error = "OS CSPRNG failed."; return res; }
    const auto gcm_key = derive_gcm_key(pin, salt);
    const std::string pin_hash = hash_pin(pin);
    bool ok = send_all(sock, kMagicV3, 4) &&
              send_all(sock, salt, 16) &&
              send_all(sock, pin_hash.data(), 64) &&
              send_all(sock, &kTypeText, 1) &&
              send_u32(sock, 4) &&
              send_all(sock, "text", 4) &&
              send_u64(sock, text.size()) &&
              send_all(sock, sha.data(), 64);

    std::size_t off = 0;
    while (ok && off < text.size()) {
        const std::size_t clen = std::min<std::size_t>(65536, text.size() - off);
        std::uint8_t iv[12]{}, tag[16]{};
        std::vector<std::uint8_t> cipher(clen);
        ok = random_bytes_os(iv, 12) &&
             aes256_gcm_crypt(true, gcm_key, iv,
                              reinterpret_cast<const std::uint8_t*>(text.data() + off),
                              clen, cipher.data(), tag) &&
             send_u32(sock, static_cast<std::uint32_t>(clen)) &&
             send_all(sock, iv, 12) &&
             send_all(sock, tag, 16) &&
             send_all(sock, cipher.data(), clen);
        off += clen;
    }

    std::uint8_t ack = 0;
    if (ok && recv_all(sock, &ack, 1)) {
        if (ack == 'O') { res.ok = true; res.bytes_sent = text.size(); }
        else if (ack == 'P') res.error = "Rejected: wrong PIN.";
        else res.error = "Rejected: integrity/GCM verification failed.";
    } else if (ok) {
        res.error = "Receiver closed connection before acknowledging.";
    } else {
        res.error = "Encrypted write failed.";
    }
    closesocket(sock);
    return res;
#else
    (void)host; (void)port; (void)pin; (void)text; (void)encrypt;
    return {false, 0, 0, 0, "Windows-only."};
#endif
}

DropTransferResult send_clipboard_image(const std::string& host,
                                        std::uint16_t port,
                                        const std::string& pin,
                                        DropProgress* progress,
                                        bool encrypt) {
    int w = 0, h = 0;
    std::vector<std::uint8_t> rgba;
    if (!read_clipboard_image_rgba(w, h, rgba)) {
        return {false, 0, 0, 0, "No image found in clipboard (CF_DIB)."};
    }

    const std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &now);
#else
    localtime_r(&now, &tm_buf);
#endif
    char stamp[32]{};
    std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm_buf);
    const auto tmp_png = std::filesystem::temp_directory_path() / (std::string("clipboard_") + stamp + ".png");
    if (!hb::write_rgba_png(tmp_png, w, h, rgba.data())) {
        return {false, 0, 0, 0, "Failed encoding clipboard image to PNG."};
    }

    const auto res = send_file(host, port, pin, tmp_png, progress, encrypt);
    std::error_code ec;
    std::filesystem::remove(tmp_png, ec);
    return res;
}

} // namespace hb::drop
