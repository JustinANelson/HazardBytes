#include "hb/hash.hpp"
#include "hb/toolbox/catalog.hpp"
#include "hb/toolbox/downloader.hpp"
#include "hb/version.hpp"

#include "hb/files.hpp"
#include <windows.h>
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

        // 4b. A failed update (missing dependency) leaves the installed app untouched
        {
            const auto broken_repo = tmp / "broken_repo";
            std::filesystem::create_directories(broken_repo, ec);
            { std::ofstream out(broken_repo / "source.bin", std::ios::binary); out << "abc"; }
            { std::ofstream out(pkg_dest / "source.bin", std::ios::binary | std::ios::trunc); out << "OLD"; }
            hb::toolbox::AppCatalogEntry broken = pkg;
            broken.download_url = (broken_repo / "source.bin").string();
            CHECK(!hb::toolbox::download_app_with_deps(broken, pkg_dest).ok);
            CHECK(std::filesystem::exists(pkg_dest / "pdfium.dll", ec));
            std::ifstream in(pkg_dest / "source.bin", std::ios::binary);
            std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            CHECK(body == "OLD");
        }
        // 4c. A successful update replaces both files and cleans up its staging folder
        {
            CHECK(hb::toolbox::download_app_with_deps(pkg, pkg_dest).ok);
            CHECK(hb::sha256_file_hex(pkg_dest / "source.bin") == abc_sha);
            CHECK(!std::filesystem::exists(pkg_dest / ".hb_staging", ec));
        }

        // 5. SHA256SUMS.txt parsing
        const std::string sums_text =
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  hb_pdf.exe\n"
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 *pdfium.dll\n";
        const auto parsed = hb::toolbox::parse_sha256sums(sums_text);
        CHECK(parsed.size() == 2);
        CHECK(parsed.at("hb_pdf.exe") == abc_sha);
        CHECK(parsed.at("pdfium.dll") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

        // 6. Atomic replace preserves existing file on SHA mismatch
        const auto existing_dest = tmp / "keep.bin";
        {
            std::ofstream out(existing_dest, std::ios::binary);
            out << "ORIGINAL";
        }
        const auto mismatch_res = hb::toolbox::download_file_verified(
            src.string(), existing_dest,
            "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
        CHECK(!mismatch_res.ok);
        {
            std::ifstream in(existing_dest, std::ios::binary);
            std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            CHECK(body == "ORIGINAL");
        }

        // 7. Strict SHA-256 refuses unverified remote HTTP downloads without manifest entry
        hb::toolbox::AppCatalogEntry remote_unverified{};
        remote_unverified.id = "fake";
        remote_unverified.name = "Fake Remote";
        remote_unverified.exe_name = "hb_fake_missing.exe";
        remote_unverified.download_url = "https://127.0.0.1:1/hb_fake_missing.exe";
        const auto refused = hb::toolbox::download_app_with_deps(remote_unverified, tmp / "unverified_out", nullptr, nullptr, true);
        CHECK(!refused.ok);
        CHECK(refused.error.find("SHA-256") != std::string::npos);

        // 8. Export offline USB kit writes portable.flag + ready app + companion DLL
        const auto kit_dir = tmp / "usb_kit";
        const auto fake_tb = tmp / "hb_toolbox.exe";
        {
            std::ofstream out(fake_tb, std::ios::binary);
            out << "tb-bin";
        }
        const auto kit = hb::toolbox::export_offline_usb_kit({pkg}, fake_tb, tmp / "none", true, pkg_dest, kit_dir);
        CHECK(kit.ok);
        CHECK(std::filesystem::exists(kit_dir / "portable.flag", ec));
        CHECK(std::filesystem::exists(kit_dir / "hb_toolbox.exe", ec));
        CHECK(std::filesystem::exists(kit_dir / "source.bin", ec));
        CHECK(std::filesystem::exists(kit_dir / "pdfium.dll", ec));

        // 9. cleanup_stale_old_binary removes leftover .old file cleanly
        const auto fake_old = tmp / "hb_toolbox.exe.old";
        {
            std::ofstream out(fake_old, std::ios::binary);
            out << "old";
        }
        hb::toolbox::cleanup_stale_old_binary(fake_tb);
        CHECK(!std::filesystem::exists(fake_old, ec));

        // 10. read_exe_product_version returns empty cleanly on non-PE files
        CHECK(hb::toolbox::read_exe_product_version(src).empty());

        // 11. default_catalog has 10 apps
        CHECK(hb::toolbox::default_catalog().size() == 10);

        // 11b. Downloads are tied to this exact version, never "releases/latest"
        for (const auto& app : hb::toolbox::default_catalog()) {
            CHECK(app.download_url == hb::toolbox::release_asset_url(std::string("v") + hb::kVersion, app.exe_name));
        }
        CHECK(hb::toolbox::catalog_for_release(hb::toolbox::default_catalog(), "v9.9.9")[0].download_url ==
              "https://github.com/JustinANelson/HazardBytes/releases/download/v9.9.9/hb_sweep.exe");

        // 11c. Update check reads the newest release and never offers a downgrade
        CHECK(hb::toolbox::parse_newest_release_tag(
                  "<link href=\"https://github.com/a/b/releases\"/><link href=\"https://github.com/a/b/releases/tag/v0.1.0-alpha.8\"/>"
                  "<link href=\"https://github.com/a/b/releases/tag/v0.1.0-alpha.6\"/>") == "v0.1.0-alpha.8");
        CHECK(hb::toolbox::parse_newest_release_tag("no releases").empty());
        CHECK(hb::toolbox::is_newer_version("v0.1.0-alpha.10", "0.1.0-alpha.8"));
        CHECK(!hb::toolbox::is_newer_version("v0.1.0-alpha.6", "0.1.0-alpha.8"));
        CHECK(!hb::toolbox::is_newer_version("v0.1.0-alpha.8", "0.1.0-alpha.8"));
        CHECK(hb::toolbox::is_newer_version("v0.1.0", "0.1.0-alpha.8"));
        CHECK(hb::toolbox::is_newer_version("v0.1.0-beta.1", "0.1.0-alpha.8"));
        CHECK(!hb::toolbox::is_newer_version("nonsense", "0.1.0-alpha.8"));

        // 12. verify_local_manifest checks match, mismatch, and missing entries
        std::unordered_map<std::string, std::string> sums;
        CHECK(hb::toolbox::verify_local_manifest(src, sums) == hb::toolbox::VerifyState::Unchecked);
        sums["source.bin"] = abc_sha;
        CHECK(hb::toolbox::verify_local_manifest(src, sums) == hb::toolbox::VerifyState::Verified);
        sums["source.bin"] = "0000000000000000000000000000000000000000000000000000000000000000";
        CHECK(hb::toolbox::verify_local_manifest(src, sums) == hb::toolbox::VerifyState::Mismatch);
        CHECK(hb::toolbox::verify_local_manifest(tmp / "nonexistent.exe", sums) == hb::toolbox::VerifyState::Unchecked);

        // Shared helpers: folders with accents, and writes that keep the old file when they fail
        {
            CHECK(SetEnvironmentVariableW(L"HB_TEST_DIR", L"C:\\Jos\u00e9 \u65e5\u672c") != 0);
            CHECK(hb::env_path("HB_TEST_DIR") == std::filesystem::path(L"C:\\Jos\u00e9 \u65e5\u672c"));
            CHECK(hb::path_utf8(hb::env_path("HB_TEST_DIR")) == "C:\\Jos\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC");
            CHECK(hb::env_path("HB_TEST_NOT_SET").empty());

            const auto keep = tmp / "keep.txt";
            CHECK(hb::write_file_atomic(keep, "first") && hb::write_file_atomic(keep, "second"));
            HANDLE h = CreateFileW(keep.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            std::string why;
            CHECK(!hb::write_file_atomic(keep, "third", &why) && !why.empty());
            CloseHandle(h);
            std::ifstream in(keep);
            std::string text;
            in >> text;
            CHECK(text == "second" && !std::filesystem::exists(tmp / "keep.txt.part"));
        }

        // Run Once refuses a download without published checksums (nothing listens on this address)
        {
            hb::toolbox::AppCatalogEntry app{};
            app.id = "x";
            app.name = "X";
            app.exe_name = "x.exe";
            const auto r = hb::toolbox::run_once_ephemeral(app, {}, "http://127.0.0.1:9/x.exe", {}, {}, nullptr, nullptr);
            CHECK(!r.launched && r.cleaned_up && r.error.find("unverified") != std::string::npos);
        }

        // 13. default_recommended_apps has 15 companion apps & detect_recommended_app_exe works
        const auto recs = hb::toolbox::default_recommended_apps();
        CHECK(recs.size() == 15);
        for (const auto& r : recs) {
            CHECK(!r.id.empty());
            CHECK(!r.name.empty());
            CHECK(!r.category.empty());
            CHECK(!r.homepage_url.empty());
            CHECK(!r.exe_candidates.empty());
        }
        CHECK(hb::toolbox::detect_recommended_app_exe(recs[0], tmp / "none", tmp / "none2", src) == src);
        const auto fake_7z = tmp / "7zFM.exe";
        {
            std::ofstream out(fake_7z, std::ios::binary);
            out << "fake";
        }
        CHECK(hb::toolbox::detect_recommended_app_exe(recs[0], tmp / "none", tmp) == fake_7z);

        std::filesystem::remove_all(tmp, ec);
    }

    std::cout << "All hb_toolbox_tests passed.\n";
    return 0;
}
