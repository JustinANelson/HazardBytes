#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace hb::serial {

struct SerialPortInfo {
    std::string port;          // e.g. "COM4"
    std::string friendly_name; // e.g. "USB Serial Device (COM4)"
};

struct SerialConfig {
    std::string port;
    int baud = 115200;
    int data_bits = 8;
    int stop_bits = 1;  // 1 or 2
    char parity = 'N';  // 'N', 'E', 'O'
    bool dtr = true;
    bool rts = false;
};

enum class EolMode : int {
    None = 0,
    LF = 1,
    CR = 2,
    CRLF = 3,
};

struct SerialChunk {
    int dir = 0; // 0 = RX, 1 = TX, 2 = SYS
    std::string timestamp;
    std::vector<std::uint8_t> bytes;
};

class SerialPort {
public:
    SerialPort() = default;
    ~SerialPort();
    SerialPort(const SerialPort&) = delete;
    SerialPort& operator=(const SerialPort&) = delete;

    bool open(const SerialConfig& cfg, std::string* err = nullptr);
    void close();
    bool is_open() const;

    bool set_dtr(bool on);
    bool set_rts(bool on);

    int read_bytes(std::uint8_t* dst, std::size_t max_len, bool* disconnected_out = nullptr);
    int write_bytes(const std::uint8_t* src, std::size_t len, std::string* err = nullptr);

private:
#ifdef _WIN32
    void* handle_ = nullptr;
#endif
};

std::vector<SerialPortInfo> list_serial_ports();
std::vector<std::uint8_t> apply_line_ending(std::string_view text, EolMode eol);
bool parse_hex_input(std::string_view hex_str, std::vector<std::uint8_t>& out, std::string* err = nullptr);
std::string format_hex_dump(const std::uint8_t* data, std::size_t len, std::size_t bytes_per_row = 16);
bool export_session_log(const std::filesystem::path& path,
                        const std::vector<SerialChunk>& chunks,
                        bool hex_mode,
                        bool show_timestamps);

} // namespace hb::serial
