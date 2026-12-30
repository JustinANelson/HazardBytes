#include "hb/serial/serial.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL [" << __LINE__ << "]: " #cond << '\n';                    \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    // 1. parse_hex_input
    {
        std::vector<std::uint8_t> bytes;
        std::string err;
        CHECK(hb::serial::parse_hex_input("01 03 0x0A FF", bytes, &err));
        CHECK(bytes.size() == 4 && bytes[0] == 0x01 && bytes[1] == 0x03 && bytes[2] == 0x0A && bytes[3] == 0xFF);
        CHECK(hb::serial::parse_hex_input("DEADBEEF", bytes, &err));
        CHECK(bytes.size() == 4 && bytes[0] == 0xDE && bytes[3] == 0xEF);
        CHECK(!hb::serial::parse_hex_input("ABC", bytes, &err));
        CHECK(!hb::serial::parse_hex_input("01 ABC 2", bytes, &err));
        CHECK(!hb::serial::parse_hex_input("0x", bytes, &err));
        CHECK(hb::serial::parse_hex_input("1 3 0 0x2", bytes, &err));
        CHECK(bytes == (std::vector<std::uint8_t>{1, 3, 0, 2})); // used to become 13 02
        CHECK(!hb::serial::parse_hex_input("ZZ", bytes, &err));
    }

    // 2. format_hex_dump
    {
        const std::uint8_t sample[] = {'H', 'e', 'l', 'l', 'o', 0x00, 0x0A};
        const std::string dump = hb::serial::format_hex_dump(sample, sizeof(sample), 8);
        CHECK(dump.find("0000  48 65 6C 6C 6F 00 0A") != std::string::npos);
        CHECK(dump.find("|Hello..|") != std::string::npos);
    }

    // 3. apply_line_ending
    {
        CHECK(hb::serial::apply_line_ending("AT", hb::serial::EolMode::None).size() == 2);
        CHECK(hb::serial::apply_line_ending("AT", hb::serial::EolMode::LF) == (std::vector<std::uint8_t>{'A', 'T', '\n'}));
        CHECK(hb::serial::apply_line_ending("AT", hb::serial::EolMode::CR) == (std::vector<std::uint8_t>{'A', 'T', '\r'}));
        CHECK(hb::serial::apply_line_ending("AT", hb::serial::EolMode::CRLF) == (std::vector<std::uint8_t>{'A', 'T', '\r', '\n'}));
    }

    // 4. list_serial_ports executes cleanly
    {
        (void)hb::serial::list_serial_ports();
    }

    // 5. export_session_log (ASCII & HEX)
    {
        const auto tmp = std::filesystem::temp_directory_path() / "hb_serial_test_dir";
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
        std::filesystem::create_directories(tmp, ec);

        std::vector<hb::serial::SerialChunk> chunks = {
            {1, "12:00:00.001", {'A', 'T', '\r', '\n'}},
            {0, "12:00:00.015", {'O', 'K', '\r', '\n'}},
        };
        const auto asc_path = tmp / "session_ascii.log";
        const auto hex_path = tmp / "session_hex.log";
        CHECK(hb::serial::export_session_log(asc_path, chunks, false, true));
        CHECK(hb::serial::export_session_log(hex_path, chunks, true, true));
        CHECK(std::filesystem::file_size(asc_path, ec) > 10);
        CHECK(std::filesystem::file_size(hex_path, ec) > 30);
        std::filesystem::remove_all(tmp, ec);
    }

    std::cout << "All hb_serial_tests passed.\n";
    return 0;
}
