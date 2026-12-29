#include "hb/drop/drop.hpp"
#include "hb/hash.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL [" << __LINE__ << "]: " #c << '\n'; return 1; } } while (0)

int main() {
    // 1. Adapter listing returns at least one IPv4 entry
    const auto adapters = hb::drop::list_local_adapters();
    CHECK(!adapters.empty());
    CHECK(!adapters.front().ipv4.empty());

    const auto tmp = std::filesystem::temp_directory_path() / "hb_drop_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp / "rx", ec);
    std::filesystem::create_directories(tmp / "batch_src", ec);
    CHECK(!ec);

    hb::drop::DropServer server;
    std::string err;
    constexpr std::uint16_t kPort = 45899;
    CHECK(server.start(kPort, "1234", tmp / "rx", &err, true));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // 2. Wrong PIN must be rejected cleanly
    const auto bad = hb::drop::send_text("127.0.0.1", kPort, "9999", "secret");
    CHECK(!bad.ok);

    // 3. Valid PIN text transfer
    const auto good_txt = hb::drop::send_text("127.0.0.1", kPort, "1234", "Hello HazardBytes LAN!");
    CHECK(good_txt.ok);

    // 4. Valid PIN file transfer with SHA-256 verification
    const auto src_file = tmp / "batch_src" / "plan_note.bin";
    const auto src_file2 = tmp / "batch_src" / "spec.txt";
    {
        std::ofstream out(src_file, std::ios::binary);
        out << std::string(4096, 'Z');
    }
    {
        std::ofstream out(src_file2, std::ios::binary);
        out << "Section 03 30 00 Cast-in-Place Concrete";
    }
    const std::string expected_sha = hb::sha256_file_hex(src_file);

    hb::drop::DropProgress prog;
    const auto batch_res = hb::drop::send_batch("127.0.0.1", kPort, "1234", {tmp / "batch_src"}, &prog);
    CHECK(batch_res.ok);
    CHECK(batch_res.files_sent == 2);
    CHECK(prog.files_done.load() == 2);

    // 5. Resending with skip_existing=true skips identical files cleanly
    const auto skip_res = hb::drop::send_file("127.0.0.1", kPort, "1234", src_file);
    CHECK(skip_res.ok);
    CHECK(skip_res.files_skipped == 1);

    const auto rx = server.received_items();
    CHECK(rx.size() == 4);
    CHECK(!rx[0].is_file && rx[0].name_or_text == "Hello HazardBytes LAN!");
    CHECK(rx[3].is_file && rx[3].skipped_identical);
    CHECK(hb::sha256_file_hex(tmp / "rx" / "plan_note.bin") == expected_sha);

    server.stop();
    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_drop_tests passed.\n";
    return 0;
}
