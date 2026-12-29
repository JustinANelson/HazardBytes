#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace hb::drop {

constexpr std::uint16_t kDefaultPort = 45890;
constexpr std::uint16_t kDiscoveryPort = 45891;

struct NetAdapter {
    std::string label;
    std::string ipv4;
    bool is_lan = false; // true for RFC1918 (192.168.*, 10.*, 172.16-31.*)
};

struct DiscoveredPeer {
    std::string name;
    std::string ip;
    std::uint16_t port = kDefaultPort;
    std::uint64_t last_seen_ms = 0;
};

enum class ConflictPolicy : int {
    SkipIdentical = 0,
    AutoRename = 1,
    Overwrite = 2,
};

struct DropProgress {
    std::atomic<std::uint64_t> bytes_done{0};
    std::atomic<std::uint64_t> bytes_total{0};
    std::atomic<double> bytes_per_sec{0.0};
    std::atomic<int> files_done{0};
    std::atomic<int> files_total{0};
    std::atomic<bool> cancel{false};
    std::atomic<bool> paused{false};

    void reset() {
        bytes_done.store(0, std::memory_order_relaxed);
        bytes_total.store(0, std::memory_order_relaxed);
        bytes_per_sec.store(0.0, std::memory_order_relaxed);
        files_done.store(0, std::memory_order_relaxed);
        files_total.store(0, std::memory_order_relaxed);
        cancel.store(false, std::memory_order_relaxed);
        paused.store(false, std::memory_order_relaxed);
    }
};

struct ReceivedItem {
    bool is_file = false;
    bool skipped_identical = false;
    std::string name_or_text;
    std::filesystem::path saved_path;
    std::uint64_t bytes = 0;
    bool sha_verified = false;
    std::string peer_ip;
};

struct DropTransferResult {
    bool ok = false;
    std::uint64_t bytes_sent = 0;
    int files_sent = 0;
    int files_skipped = 0;
    std::string error;
};

struct QrMatrix {
    int size = 0;
    std::vector<std::uint8_t> modules; // row-major: 1 = dark, 0 = light

    bool at(int x, int y) const noexcept {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[static_cast<std::size_t>(y * size + x)] != 0;
    }
};

std::vector<NetAdapter> list_local_adapters();
std::vector<std::string> list_local_ipv4s();

// Pure C++ ISO/IEC 18004 QR generator (Byte mode, ECC Level L, Versions 1-4).
QrMatrix generate_qr_code(std::string_view text);

// Reads a bitmap image from the Windows clipboard (CF_DIB) as top-down RGBA8.
bool read_clipboard_image_rgba(int& out_width, int& out_height, std::vector<std::uint8_t>& out_rgba);

class LanDiscovery {
public:
    LanDiscovery() = default;
    ~LanDiscovery();

    LanDiscovery(const LanDiscovery&) = delete;
    LanDiscovery& operator=(const LanDiscovery&) = delete;

    void start(const std::string& display_name);
    void stop();
    void set_announce(bool enabled, std::uint16_t listen_port);
    std::vector<DiscoveredPeer> peers() const;

private:
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> announce_{false};
    std::atomic<std::uint16_t> announce_port_{kDefaultPort};
    std::uintptr_t sock_ = ~std::uintptr_t{0};
    std::thread worker_;
    mutable std::mutex mutex_;
    std::vector<DiscoveredPeer> peers_;
};

class DropServer {
public:
    DropServer() = default;
    ~DropServer();

    DropServer(const DropServer&) = delete;
    DropServer& operator=(const DropServer&) = delete;

    bool start(std::uint16_t port,
               const std::string& pin,
               const std::filesystem::path& save_dir,
               std::string* error_out = nullptr,
               bool skip_existing = false,
               ConflictPolicy conflict_policy = ConflictPolicy::SkipIdentical);
    void stop();
    bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    std::vector<ReceivedItem> received_items() const;
    const DropProgress& receive_progress() const noexcept { return rx_progress_; }
    std::string active_receive_name() const;

private:
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_flag_{false};
    std::uintptr_t listen_sock_ = ~std::uintptr_t{0};
    std::thread worker_;
    mutable std::mutex items_mutex_;
    std::vector<ReceivedItem> items_;
    DropProgress rx_progress_;
    std::string active_rx_name_;
};

DropTransferResult send_file(const std::string& host,
                             std::uint16_t port,
                             const std::string& pin,
                             const std::filesystem::path& file_path,
                             DropProgress* progress = nullptr,
                             bool encrypt = true);

DropTransferResult send_batch(const std::string& host,
                              std::uint16_t port,
                              const std::string& pin,
                              const std::vector<std::filesystem::path>& paths,
                              DropProgress* progress = nullptr,
                              bool encrypt = true);

DropTransferResult send_text(const std::string& host,
                             std::uint16_t port,
                             const std::string& pin,
                             const std::string& text,
                             bool encrypt = true);

DropTransferResult send_clipboard_image(const std::string& host,
                                        std::uint16_t port,
                                        const std::string& pin,
                                        DropProgress* progress = nullptr,
                                        bool encrypt = true);

} // namespace hb::drop
