#include "hb/log/log_reader.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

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

    lf.close();
    std::filesystem::remove_all(tmp, ec);
    std::cout << "All hb_log_tests passed.\n";
    return 0;
}
