#include "hb/log/log_reader.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL [" << __LINE__ << "]: " #cond << '\n';                    \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    const auto tmp = std::filesystem::temp_directory_path() / "hb_log_test_dir";
    std::error_code ec;
    std::filesystem::remove_all(tmp, ec);
    std::filesystem::create_directories(tmp, ec);
    const auto path = tmp / "sample.log";

    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "2026-01-01 [INFO] startup ok\n"
            << "2026-01-01 [WARN] slow disk\n"
            << "2026-01-01 [ERROR] connection lost\n"
            << "2026-01-01 [INFO] payload={\"a\":1,\"b\":[true,null,\"hi\"]}\n";
    }

    hb::log::LogFile lf;
    std::string err;
    CHECK(lf.open(path, &err));
    CHECK(lf.line_count() == 4);
    CHECK(lf.read_line(0) == "2026-01-01 [INFO] startup ok");
    CHECK(lf.read_line(2) == "2026-01-01 [ERROR] connection lost");

    // Live append
    {
        std::ofstream out(path, std::ios::binary | std::ios::app);
        out << "2026-01-01 [FATAL] crash\n";
    }
    bool trunc = false;
    CHECK(lf.check_for_updates(trunc));
    CHECK(!trunc);
    CHECK(lf.line_count() == 5);
    CHECK(lf.read_line(4) == "2026-01-01 [FATAL] crash");

    // Substring & regex filters
    auto f_ci = hb::log::filter_lines(lf, "error", false, false);
    CHECK(f_ci.size() == 1 && f_ci[0] == 2);
    auto f_cs = hb::log::filter_lines(lf, "error", true, false);
    CHECK(f_cs.empty());
    auto f_rx = hb::log::filter_lines(lf, "ERROR|FATAL", true, true);
    CHECK(f_rx.size() == 2 && f_rx[0] == 2 && f_rx[1] == 4);

    // Highlight rules
    const auto rules = hb::log::default_highlight_rules();
    CHECK(hb::log::match_highlight_rule(lf.read_line(2), rules) == 0); // ERROR
    CHECK(hb::log::match_highlight_rule(lf.read_line(1), rules) == 1); // WARN
    CHECK(hb::log::match_highlight_rule(lf.read_line(0), rules) == 2); // INFO

    // JSON pretty-print
    std::string pretty;
    CHECK(hb::log::try_pretty_print_json(lf.read_line(3), pretty));
    CHECK(pretty.find("\"a\": 1") != std::string::npos);
    CHECK(!hb::log::try_pretty_print_json("plain non-json text", pretty));

    // Truncate / rotate
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "rotated line\n";
    }
    CHECK(lf.check_for_updates(trunc));
    CHECK(trunc);
    CHECK(lf.line_count() == 1);
    CHECK(lf.read_line(0) == "rotated line");

    // A regular expression on a very long line neither freezes nor crashes, and still finds things
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << std::string(40000, 'a') << '\n' << std::string(3090, 'a') << "NEEDLE42" << std::string(9000, 'a') << '\n' << "short aa\n";
    }
    CHECK(lf.check_for_updates(trunc) && trunc); // started over, and already longer than before
    CHECK(lf.line_count() == 3);
    const auto started = std::chrono::steady_clock::now();
    CHECK(hb::log::filter_lines(lf, "(a|b)*z", false, true).empty());
    CHECK(hb::log::filter_lines(lf, "NEEDLE[0-9]+", true, true) == std::vector<std::size_t>{1});
    CHECK(hb::log::filter_lines(lf, "^short", true, true) == std::vector<std::size_t>{2});
    CHECK(hb::log::filter_lines(lf, "^NEEDLE", true, true).empty());
    CHECK(hb::log::filter_lines(lf, "a$", true, true).size() == 3);
    std::cout << "long-line regex: " << std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - started).count() << " ms\n";

    // Started over with exactly the same size
    const auto write = [&](const std::string& s) { std::ofstream(path, std::ios::binary | std::ios::trunc) << s; };
    write("first run\n");
    lf.check_for_updates(trunc);
    write("other run\n");
    CHECK(lf.check_for_updates(trunc) && trunc && lf.read_line(0) == "other run");
    CHECK(!lf.check_for_updates(trunc));

    // Rotated by renaming: the new file of that name is followed
    std::filesystem::rename(path, tmp / "sample.log.1");
    CHECK(!lf.check_for_updates(trunc)); // nothing there yet
    write("other run\nafter rotation\n");
    CHECK(lf.check_for_updates(trunc) && trunc && lf.line_count() == 2 && lf.read_line(1) == "after rotation");

    // UTF-16 with a byte order mark, as Windows Installer writes it, also while it grows
    {
        const auto utf16 = [](std::u16string_view s, bool big) {
            std::string out;
            for (const char16_t c : s) {
                const char lo = static_cast<char>(c & 0xFF), hi = static_cast<char>(c >> 8);
                out += big ? hi : lo;
                out += big ? lo : hi;
            }
            return out;
        };
        for (const bool big : {false, true}) {
            write(utf16(u"\uFEFFMSI start\r\n\u0A41 Gr\u00F6\u00DFe \U0001F600\r\nReturn value 3", big));
            hb::log::LogFile w;
            CHECK(w.open(path, &err) && w.line_count() == 3);
            CHECK(w.read_line(0) == "MSI start");
            CHECK(w.read_line(1) == "\xE0\xA9\x81 Gr\xC3\xB6\xC3\x9F" "e \xF0\x9F\x98\x80");
            CHECK(hb::log::filter_lines(w, "return VALUE 3", false, false) == std::vector<std::size_t>{2});
            { std::ofstream(path, std::ios::binary | std::ios::app) << utf16(u".\r\nlast", big) << 'x'; } // half a character
            CHECK(w.check_for_updates(trunc) && !trunc && w.line_count() == 4);
            CHECK(w.read_line(2) == "Return value 3." && w.read_line(3) == "last");
        }
    }
    write("\xEF\xBB\xBF" "with mark\n\n\nend");
    CHECK(lf.check_for_updates(trunc) && lf.line_count() == 4 && lf.read_line(0) == "with mark" && lf.read_line(3) == "end");

    // Filtering in the background while the window reads other lines
    {
        std::string body;
        for (int i = 0; i < 60000; ++i) body += "line " + std::to_string(i) + (i % 100 == 0 ? " HIT\n" : " plain text to fill it up\n");
        write(body);
        CHECK(lf.check_for_updates(trunc) && lf.line_count() == 60000);
        std::vector<std::size_t> hits;
        std::atomic<bool> done{false};
        std::thread t([&] { hits = hb::log::filter_lines(lf, "HIT", true, false); done = true; });
        bool right = true;
        for (std::size_t i = 0; !done || i < 2000; i += 7919) {
            const std::size_t n = i % 60000;
            right = right && lf.read_line(n).starts_with("line " + std::to_string(n) + " ");
        }
        t.join();
        CHECK(right && hits.size() == 600 && hits[1] == 100);
        CHECK(hb::log::filter_lines(lf, "HIT", true, false, nullptr, nullptr, 59901).empty());
        CHECK(hb::log::filter_lines(lf, "HIT", true, false, nullptr, nullptr, 59900).size() == 1);
        std::atomic<bool> stop{true};
        hb::log::LogFile c;
        CHECK(!c.open(path, &err, &stop) && !c.is_open());
    }

    lf.close();
    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_log_tests passed.\n";
    return 0;
}
