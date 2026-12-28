#include "hb/hash.hpp"
#include "hb/toolbox/catalog.hpp"
#include "hb/toolbox/downloader.hpp"

#include <cstring>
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
    // 1. NIST SHA-256 test vector for "abc"
    const char* msg = "abc";
    const std::string abc_sha = hb::sha256_bytes_hex(reinterpret_cast<const std::uint8_t*>(msg), 3);
    CHECK(abc_sha == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // 2. Verified download from local file (match + mismatch deletes .part)
    {
        const auto tmp = std::filesystem::temp_directory_path() / "hb_toolbox_test_dir";
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
        std::filesystem::create_directories(tmp, ec);
        CHECK(!ec);

        const auto src = tmp / "source.bin";
        {
            std::ofstream out(src, std::ios::binary);
            out.write(msg, 3);
        }

        const auto good_dest = tmp / "good.bin";
        const auto good_res = hb::toolbox::download_file_verified(src.string(), good_dest, abc_sha);
        CHECK(good_res.ok);
        CHECK(good_res.sha256_hex == abc_sha);
        CHECK(std::filesystem::exists(good_dest, ec));

        const auto bad_dest = tmp / "bad.bin";
        const auto bad_res = hb::toolbox::download_file_verified(
            src.string(), bad_dest, "0000000000000000000000000000000000000000000000000000000000000000");
        CHECK(!bad_res.ok);
        CHECK(!std::filesystem::exists(bad_dest, ec));
        std::filesystem::path bad_part = bad_dest;
        bad_part += ".part";
        CHECK(!std::filesystem::exists(bad_part, ec));

        // 3. find_local_app_exe discovers executable in custom repo folder
        hb::toolbox::AppCatalogEntry entry{};
        entry.id = "demo";
        entry.exe_name = "source.bin";
        const auto found = hb::toolbox::find_local_app_exe(entry, tmp / "nonexistent", true, tmp);
        CHECK(found == src);

        // 4. download_app_with_deps packages companion dependency alongside executable
        const auto dep_src = tmp / "pdfium.dll";
        {
            std::ofstream out(dep_src, std::ios::binary);
            out << "fake-dll";
        }
        hb::toolbox::AppCatalogEntry pkg{};
        pkg.id = "pdf_demo";
        pkg.name = "PDF Demo";
        pkg.exe_name = "source.bin";
        pkg.extra_files = {"pdfium.dll"};
        pkg.download_url = src.string();
        pkg.sha256 = abc_sha;

        const auto pkg_dest = tmp / "installed_pdf";
        const auto pkg_res = hb::toolbox::download_app_with_deps(pkg, pkg_dest);
        CHECK(pkg_res.ok);
        CHECK(std::filesystem::exists(pkg_dest / "source.bin", ec));
        CHECK(std::filesystem::exists(pkg_dest / "pdfium.dll", ec));
        CHECK(hb::toolbox::derive_sibling_url(
                  "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_pdf.exe",
                  "pdfium.dll") ==
              "https://github.com/JustinANelson/HazardBytes/releases/latest/download/pdfium.dll");

        std::filesystem::remove_all(tmp, ec);
    }

    std::cout << "All hb_toolbox_tests passed.\n";
    return 0;
}
