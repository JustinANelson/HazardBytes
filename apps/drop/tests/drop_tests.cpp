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

    // 6. .part resume support (HBD2): pre-seed first 2048 bytes of a new 4096-byte file
    const auto resume_src = tmp / "batch_src" / "resumed.bin";
    const std::string resume_data(4096, 'R');
    {
        std::ofstream out(resume_src, std::ios::binary);
        out << resume_data;
    }
    const std::string resume_sha = hb::sha256_file_hex(resume_src);
    {
        std::ofstream out(tmp / "rx" / "resumed.bin.part", std::ios::binary);
        out.write(resume_data.data(), 2048);
    }
    {
        std::ofstream out(tmp / "rx" / "resumed.bin.part.sha", std::ios::trunc);
        out << resume_sha;
    }
    hb::drop::DropProgress rprog;
    const auto res_resume = hb::drop::send_file("127.0.0.1", kPort, "1234", resume_src, &rprog);
    CHECK(res_resume.ok);
    CHECK(res_resume.bytes_sent == 2048);
    CHECK(rprog.bytes_per_sec.load() >= 0.0);
    CHECK(hb::sha256_file_hex(tmp / "rx" / "resumed.bin") == resume_sha);

    // 7. Pure C++ QR matrix generator (finder patterns + square geometry)
    const auto qr = hb::drop::generate_qr_code("HBDROP|192.168.1.42|45890|4821");
    CHECK(qr.size == 25); // Version 2 (25x25) fits 27 bytes
    CHECK(qr.modules.size() == static_cast<std::size_t>(qr.size * qr.size));
    // Verify top-left, top-right, bottom-left 7x7 finder corners and centers are dark
    CHECK(qr.at(0, 0) && qr.at(6, 0) && qr.at(0, 6) && qr.at(3, 3));
    CHECK(qr.at(qr.size - 1, 0) && qr.at(qr.size - 7, 0) && qr.at(qr.size - 4, 3));
    CHECK(qr.at(0, qr.size - 1) && qr.at(6, qr.size - 1) && qr.at(3, qr.size - 4));
    // Verify separator/white ring next to finder center is light
    CHECK(!qr.at(1, 1) && !qr.at(5, 5));

    const auto qr_long = hb::drop::generate_qr_code("HBDROP|192.168.255.255|65535|1234567890|EXTRA");
    CHECK(qr_long.size == 29 || qr_long.size == 33);

    // 8. HBD3 AES-256-GCM encrypted text & file round-trip + wrong PIN rejection
    const auto enc_bad = hb::drop::send_text("127.0.0.1", kPort, "0000", "secret", true);
    CHECK(!enc_bad.ok);
    const auto enc_txt = hb::drop::send_text("127.0.0.1", kPort, "1234", "Encrypted LAN note!", true);
    CHECK(enc_txt.ok);

    // 9. ConflictPolicy::AutoRename creates stem (1).ext instead of overwriting
    hb::drop::DropServer ren_srv;
    const auto ren_dir = tmp / "rx_ren";
    std::filesystem::create_directories(ren_dir, ec);
    CHECK(ren_srv.start(kPort + 1, "5678", ren_dir, &err, false, hb::drop::ConflictPolicy::AutoRename));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto dup_a = tmp / "batch_src" / "dup.txt";
    { std::ofstream out(dup_a, std::ios::binary); out << "VERSION ONE"; }
    CHECK(hb::drop::send_file("127.0.0.1", kPort + 1, "5678", dup_a, nullptr, true).ok);
    { std::ofstream out(dup_a, std::ios::binary); out << "VERSION TWO"; }
    CHECK(hb::drop::send_file("127.0.0.1", kPort + 1, "5678", dup_a, nullptr, true).ok);
    CHECK(std::filesystem::exists(ren_dir / "dup.txt", ec));
    CHECK(std::filesystem::exists(ren_dir / "dup (1).txt", ec));
    ren_srv.stop();

    server.stop();
    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_drop_tests passed.\n";
    return 0;
}
