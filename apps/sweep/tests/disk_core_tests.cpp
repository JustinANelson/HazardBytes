#include "hb/disk/analysis.hpp"
#include "hb/disk/cleanup.hpp"
#include "hb/disk/ntfs_mft.hpp"
#include "hb/disk/scanner.hpp"
#include "hb/disk/startup.hpp"
#include "hb/disk/tree.hpp"
#include "hb/disk/treemap.hpp"
#include "hb/disk/triage.hpp"
#include "hb/fs_links.hpp"
#include "hb/portable.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL [" << __LINE__ << "]: " #cond << '\n';                    \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    // 1. Byte formatting
    CHECK(hb::format_bytes(0) == "0 B");
    CHECK(hb::format_bytes(512) == "512 B");
    CHECK(hb::format_bytes(1024) == "1.0 KB");
    CHECK(hb::format_bytes(1024ULL * 1024ULL * 5ULL) == "5.0 MB");

    // 2. ScanTree rollup, sorting, path reconstruction, deletion recompute
    {
        hb::disk::ScanTree tree;
        tree.root_path = "C:\\TestRoot";
        const auto root = tree.add_node(hb::disk::kInvalidNode, "TestRoot", true, 0);
        const auto sub_a = tree.add_node(root, "alpha", true, 0);
        const auto sub_b = tree.add_node(root, "beta", true, 0);
        tree.add_node(sub_a, "small.txt", false, 100);
        const auto big = tree.add_node(sub_b, "big.mp4", false, 9000);
        const auto leaf = tree.add_node(sub_b, "mid.zip", false, 1000);
        tree.finalize_totals_and_sort();

        CHECK(tree.nodes[root].size == 10100);
        CHECK(tree.nodes[root].file_count == 3);
        CHECK(tree.nodes[root].dir_count == 2);

        const auto root_children = tree.children_of(root);
        CHECK(root_children.size() == 2);
        CHECK(root_children[0] == sub_b);
        CHECK(root_children[1] == sub_a);
        CHECK(tree.full_path(leaf) == "C:\\TestRoot\\beta\\mid.zip");

        // Top files & extension stats
        const auto top = hb::disk::compute_top_files(tree, root, 2);
        CHECK(top.size() == 2);
        CHECK(top[0].node_id == big);
        CHECK(top[1].node_id == leaf);

        const auto exts = hb::disk::compute_extension_stats(tree, root);
        CHECK(exts.size() == 3);
        CHECK(exts[0].ext == ".mp4");
        CHECK(exts[0].total_bytes == 9000);

        // Treemap invariants
        const auto tiles = hb::disk::compute_treemap(tree, root, hb::disk::Rect{0, 0, 400, 200}, 3, 2.0f);
        CHECK(!tiles.empty());
        for (const auto& t : tiles) {
            CHECK(t.rect.w >= 0.0f && t.rect.h >= 0.0f);
            CHECK(t.rect.x >= -0.5f && t.rect.y >= -0.5f);
            CHECK(t.rect.x + t.rect.w <= 400.5f);
            CHECK(t.rect.y + t.rect.h <= 200.5f);
        }

        // Deletion recompute
        tree.mark_deleted_and_recompute(big);
        CHECK(tree.nodes[big].is_deleted());
        CHECK(tree.nodes[sub_b].size == 1000);
        CHECK(tree.nodes[root].size == 1100);
        CHECK(tree.nodes[root].file_count == 2);
    }

    // 3. Category classification
    CHECK(hb::disk::classify_extension("movie.MKV") == hb::disk::FileCategory::Video);
    CHECK(hb::disk::classify_extension("report.pdf") == hb::disk::FileCategory::Document);
    CHECK(hb::disk::classify_extension("main.cpp") == hb::disk::FileCategory::Code);
    CHECK(hb::disk::classify_extension("archive.7z") == hb::disk::FileCategory::Archive);

    // 4. Protected system path guard
    CHECK(hb::disk::is_protected_system_path("C:\\"));
    CHECK(hb::disk::is_protected_system_path("C:\\Windows\\System32\\cmd.exe"));
    CHECK(hb::disk::is_protected_system_path("c:/Program Files/App"));
    CHECK(hb::disk::is_protected_system_path("C:\\Users"));
    CHECK(hb::disk::is_protected_system_path("C:\\pagefile.sys"));
    CHECK(hb::disk::is_protected_system_path("C:\\$Recycle.Bin"));
    CHECK(!hb::disk::is_protected_system_path("C:\\Users\\someone\\Downloads\\old.zip"));
    CHECK(!hb::disk::is_protected_system_path("D:\\Projects\\temp.bin"));

    // 5. NTFS data-run decoder (positive + negative LCN offsets + sparse run)
    {
        // Run 1: header 0x21 (len=1 byte, off=2 bytes), len=16, off=+0x0100 (256)
        // Run 2: header 0x11 (len=1 byte, off=1 byte),  len=8,  off=-0x10 (-16) -> lcn 240
        // Run 3: header 0x01 (len=1 byte, off=0 bytes), len=4,  sparse -> lcn -1
        // Terminator: 0x00
        const std::uint8_t runs_buf[] = {0x21, 16, 0x00, 0x01, 0x11, 8, 0xF0, 0x01, 4, 0x00};
        std::vector<std::pair<std::int64_t, std::uint64_t>> decoded;
        CHECK(hb::disk::decode_ntfs_data_runs(runs_buf, sizeof(runs_buf), decoded));
        CHECK(decoded.size() == 3);
        CHECK(decoded[0].first == 256 && decoded[0].second == 16);
        CHECK(decoded[1].first == 240 && decoded[1].second == 8);
        CHECK(decoded[2].first == -1 && decoded[2].second == 4);
    }

    // 6. CSV escape
    CHECK(hb::disk::csv_escape("plain.txt") == "plain.txt");
    CHECK(hb::disk::csv_escape("a,b\"c") == "\"a,b\"\"c\"");

    // 7. Real filesystem scan_sync + 3-stage SHA-256 duplicate finder + CSV export
    {
        const auto temp_root = std::filesystem::temp_directory_path() / "hb_disk_core_test_dir";
        std::error_code ec;
        std::filesystem::remove_all(temp_root, ec);
        std::filesystem::create_directories(temp_root / "nested", ec);
        CHECK(!ec);

        {
            std::string same(1200, 'A');
            std::string diff_same_size(1200, 'B');
            std::ofstream f1(temp_root / "dup1.bin", std::ios::binary); f1 << same;
            std::ofstream f2(temp_root / "nested" / "dup2.bin", std::ios::binary); f2 << same;
            std::ofstream f3(temp_root / "same_len_diff.bin", std::ios::binary); f3 << diff_same_size;
            std::ofstream f4(temp_root / "unique.bin", std::ios::binary); f4 << std::string(300, 'C');
        }

        hb::disk::ScanTree scanned = hb::disk::scan_sync(temp_root.string());
        CHECK(!scanned.nodes.empty());
        CHECK(scanned.nodes[0].file_count == 4);
        CHECK(scanned.nodes[0].dir_count == 1);
        CHECK(scanned.nodes[0].size == 3900);

        const auto dups = hb::disk::find_duplicates_sync(scanned, 0, 100);
        CHECK(dups.size() == 1);
        CHECK(dups[0].file_size == 1200);
        CHECK(dups[0].node_ids.size() == 2);
        CHECK(dups[0].wasted_bytes() == 1200);
        CHECK(dups[0].sha256_hex.size() == 64);

        const auto csv_path = temp_root / "out.csv";
        CHECK(hb::disk::export_folder_csv(scanned, 0, csv_path));
        CHECK(std::filesystem::exists(csv_path, ec));

        // Verify mtime_unix captured on scanned files and age filter works.
        const auto all_top = hb::disk::compute_top_files(scanned, 0, 10, 0);
        CHECK(!all_top.empty());
        CHECK(all_top[0].mtime_unix > 0);
        const auto stale_top = hb::disk::compute_top_files(scanned, 0, 10, 365ULL * 86400ULL);
        CHECK(stale_top.empty()); // freshly created files are not > 1 year old

        std::filesystem::remove_all(temp_root, ec);
    }

    // 8. Safe cleanup prefix filter & Authenticode triage
    {
        const auto temp_clean = std::filesystem::temp_directory_path() / "hb_cleanup_test_dir";
        std::error_code ec;
        std::filesystem::remove_all(temp_clean, ec);
        std::filesystem::create_directories(temp_clean, ec);
        CHECK(!ec);

        {
            std::ofstream t1(temp_clean / "thumbcache_32.db", std::ios::binary); t1 << std::string(200, 't');
            std::ofstream keep(temp_clean / "keep_me.dat", std::ios::binary); keep << std::string(100, 'k');
        }

        hb::disk::CleanupTarget target{};
        target.id = "test_thumb";
        target.name = "Test Thumb";
        target.paths.push_back(temp_clean);
        target.filename_prefix = "thumbcache_";

        std::vector<hb::disk::CleanupTarget> list{target};
        hb::disk::analyze_cleanup_targets(list);
        CHECK(list[0].file_count == 1);
        CHECK(list[0].total_bytes == 200);

        const auto rep = hb::disk::clean_target(list[0]);
        CHECK(rep.files_removed == 1);
        CHECK(rep.bytes_freed == 200);
        CHECK(!std::filesystem::exists(temp_clean / "thumbcache_32.db", ec));
        CHECK(std::filesystem::exists(temp_clean / "keep_me.dat", ec));

#ifdef _WIN32
        const auto unsigned_sig = hb::disk::verify_authenticode_offline(temp_clean / "keep_me.dat");
        CHECK(unsigned_sig.status == hb::disk::SignatureStatus::Unsigned);

        const auto sys_sig = hb::disk::verify_authenticode_offline("C:\\Windows\\System32\\kernel32.dll");
        CHECK(sys_sig.status == hb::disk::SignatureStatus::SignedValid);
        CHECK(!sys_sig.signer.empty());
#endif

        std::filesystem::remove_all(temp_clean, ec);
    }

    // 9. Startup command parsing, suspicious path guard, and enumeration smoke check
    {
        CHECK(hb::disk::extract_executable_path("\"C:\\Program Files\\My App\\app.exe\" --silent") ==
              "C:\\Program Files\\My App\\app.exe");
        CHECK(hb::disk::extract_executable_path("C:\\Tools\\helper.exe /tray") ==
              "C:\\Tools\\helper.exe");
        CHECK(hb::disk::is_suspicious_startup_path("C:\\Users\\bob\\AppData\\Local\\Temp\\bad.exe"));
        CHECK(hb::disk::is_suspicious_startup_path("C:\\Users\\bob\\Downloads\\setup.exe"));
        CHECK(!hb::disk::is_suspicious_startup_path("C:\\Program Files\\HazardBytes\\hb_sweep.exe"));
#ifdef _WIN32
        const std::string expanded = hb::disk::extract_executable_path("%SystemRoot%\\System32\\cmd.exe /c echo hi");
        CHECK(expanded.find('%') == std::string::npos);
        const auto startup_items = hb::disk::enumerate_startup_entries(false);
        (void)startup_items;

        // 10. Snapshot save/diff & Installed Apps enumeration
        hb::disk::ScanTree old_tree;
        old_tree.root_path = "C:\\SnapTest";
        auto r0 = old_tree.add_node(hb::disk::kInvalidNode, "SnapTest", true, 0);
        auto d0 = old_tree.add_node(r0, "Logs", true, 0);
        old_tree.add_node(d0, "a.log", false, 2ULL * 1024ULL * 1024ULL);
        old_tree.finalize_totals_and_sort();

        const auto snap_file = std::filesystem::temp_directory_path() / "hb_test_snap.hbsnap";
        CHECK(hb::disk::save_dir_snapshot(old_tree, snap_file));

        hb::disk::ScanTree new_tree;
        new_tree.root_path = "C:\\SnapTest";
        auto r1 = new_tree.add_node(hb::disk::kInvalidNode, "SnapTest", true, 0);
        auto d1 = new_tree.add_node(r1, "Logs", true, 0);
        new_tree.add_node(d1, "a.log", false, 6ULL * 1024ULL * 1024ULL);
        new_tree.finalize_totals_and_sort();

        const auto growth = hb::disk::diff_with_snapshot(new_tree, snap_file);
        CHECK(!growth.empty());
        CHECK(growth[0].delta_bytes == static_cast<std::int64_t>(4ULL * 1024ULL * 1024ULL));
        std::error_code snap_ec;
        std::filesystem::remove(snap_file, snap_ec);

        const auto installed = hb::disk::enumerate_installed_apps();
        (void)installed;

        // 11. NTFS hardlink deduplication test (hardlink pair = 0 dupes; + copy = 2 items, not 3)
        const auto hl_dir = std::filesystem::temp_directory_path() / "hb_hl_test";
        std::filesystem::remove_all(hl_dir, snap_ec);
        std::filesystem::create_directories(hl_dir, snap_ec);
        const auto f_orig = hl_dir / "orig.bin";
        const auto f_link = hl_dir / "link.bin";
        const auto f_copy = hl_dir / "copy.bin";
        {
            std::ofstream out(f_orig, std::ios::binary);
            out << std::string(4096, 'H');
        }
        std::filesystem::create_hard_link(f_orig, f_link, snap_ec);
        if (!snap_ec) {
            auto hl_only_tree = hb::disk::scan_sync(hl_dir.string());
            auto hl_only_dups = hb::disk::find_duplicates_sync(hl_only_tree, 0, 1024);
            CHECK(hl_only_dups.empty());

            std::filesystem::copy_file(f_orig, f_copy, snap_ec);
            auto hl_plus_copy = hb::disk::scan_sync(hl_dir.string());
            auto dups = hb::disk::find_duplicates_sync(hl_plus_copy, 0, 1024);
            CHECK(dups.size() == 1);
            CHECK(dups[0].node_ids.size() == 2); // orig/link deduped + copy = 2, never 3
        }
        std::filesystem::remove_all(hl_dir, snap_ec);

        // 12. Startup baseline save/diff + cleanup preview test
        const auto st_base = std::filesystem::temp_directory_path() / "hb_startup_base.hbstart";
        std::vector<hb::disk::StartupEntry> s_old = {
            {"AppA", "C:\\A.exe", "C:\\A.exe", "", hb::disk::StartupSource::HkcuRun, true},
        };
        std::vector<hb::disk::StartupEntry> s_new = {
            {"AppA", "C:\\A.exe", "C:\\A.exe", "", hb::disk::StartupSource::HkcuRun, false},
            {"AppB", "C:\\B.exe", "C:\\B.exe", "", hb::disk::StartupSource::HkcuRun, true},
        };
        CHECK(hb::disk::save_startup_baseline(s_old, st_base));
        const auto sdiff = hb::disk::diff_startup_baseline(s_new, st_base);
        CHECK(sdiff.size() == 2);
        std::filesystem::remove(st_base, snap_ec);

        const auto pv_dir = std::filesystem::temp_directory_path() / "hb_cleanup_pv";
        std::filesystem::remove_all(pv_dir, snap_ec);
        std::filesystem::create_directories(pv_dir, snap_ec);
        { std::ofstream out(pv_dir / "small.tmp"); out << "123"; }
        { std::ofstream out(pv_dir / "big.tmp"); out << std::string(2048, 'X'); }
        hb::disk::CleanupTarget pv_target{};
        pv_target.paths = {pv_dir};
        const auto pv = hb::disk::preview_cleanup_target(pv_target, 10);
        CHECK(pv.size() == 2 && pv[0].bytes == 2048);
        std::filesystem::remove_all(pv_dir, snap_ec);

        // 13. Empty folders & dev build-artifact finder
        const auto art_dir = std::filesystem::temp_directory_path() / "hb_artifacts_test";
        std::filesystem::remove_all(art_dir, snap_ec);
        std::filesystem::create_directories(art_dir / "empty_sub", snap_ec);
        std::filesystem::create_directories(art_dir / "proj" / "node_modules", snap_ec);
        { std::ofstream out(art_dir / "proj" / "node_modules" / "pkg.js", std::ios::binary); out << std::string(1024, 'J'); }
        const auto arts = hb::disk::find_empty_and_dev_artifacts(art_dir, 50);
        bool found_nm = false, found_empty = false;
        for (const auto& a : arts) {
            if (a.kind == "node_modules" && a.bytes == 1024) found_nm = true;
            if (a.kind == "Empty Folder") found_empty = true;
        }
        CHECK(found_nm && found_empty);
        std::filesystem::remove_all(art_dir, snap_ec);

        // 13b. Temp cleanup leaves recent files alone and refuses a folder that is not a temp folder
        {
            const auto age_dir = std::filesystem::temp_directory_path() / "hb_age_test";
            std::filesystem::remove_all(age_dir, snap_ec);
            std::filesystem::create_directories(age_dir / "installer", snap_ec);
            const auto old_file = age_dir / "old.tmp", new_file = age_dir / "installer" / "setup.dat";
            { std::ofstream out(old_file); out << "old"; }
            { std::ofstream out(new_file); out << "in use"; }
            { std::ofstream out(age_dir / L"odd\xD800.tmp"); out << "x"; } // not valid Unicode
            // An installer unpacks files with their original, old date; they still arrived just now.
            const auto unpacked = age_dir / "installer" / "unpacked.dll";
            { std::ofstream out(unpacked); out << "in use"; }
            for (const auto& f : {old_file, unpacked}) {
                std::filesystem::last_write_time(f, std::filesystem::file_time_type::clock::now() - std::chrono::hours(48), snap_ec);
            }
            {
                HANDLE h = CreateFileW(old_file.c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                CHECK(h != INVALID_HANDLE_VALUE);
                WIN32_FILE_ATTRIBUTE_DATA info{};
                CHECK(GetFileAttributesExW(old_file.c_str(), GetFileExInfoStandard, &info));
                CHECK(SetFileTime(h, &info.ftLastWriteTime, nullptr, nullptr));
                CloseHandle(h);
            }
            hb::disk::CleanupTarget t{};
            t.paths = {age_dir};
            t.min_age_hours = 24;
            CHECK(hb::disk::preview_cleanup_target(t, 10).size() == 1);
            std::vector<hb::disk::CleanupTarget> l{t};
            hb::disk::analyze_cleanup_targets(l);
            CHECK(l[0].file_count == 1);
            CHECK(hb::disk::clean_target(t).files_removed == 1);
            CHECK(!std::filesystem::exists(old_file, snap_ec) && std::filesystem::exists(new_file, snap_ec));
            CHECK(std::filesystem::exists(unpacked, snap_ec));
            std::filesystem::remove_all(age_dir, snap_ec);

            CHECK(hb::disk::looks_like_temp_folder("C:\\Users\\me\\AppData\\Local\\Temp"));
            CHECK(hb::disk::looks_like_temp_folder("D:\\TMP"));
            CHECK(!hb::disk::looks_like_temp_folder("C:\\Users\\me"));
            CHECK(!hb::disk::looks_like_temp_folder("D:\\Templates"));
            CHECK(hb::disk::is_protected_system_path("C:\\Users\\me"));
            CHECK(!hb::disk::is_protected_system_path("C:\\Users\\me\\Downloads"));
        }

        // 14. Cleanup must never follow a junction out of its target folder
        const auto jn_dir = std::filesystem::temp_directory_path() / "hb_junction_test";
        const auto jn_link = jn_dir / "target" / "link";
        std::filesystem::remove(jn_link, snap_ec); // unlink a leftover junction before remove_all
        std::filesystem::remove_all(jn_dir, snap_ec);
        std::filesystem::create_directories(jn_dir / "target", snap_ec);
        std::filesystem::create_directories(jn_dir / "outside" / "node_modules", snap_ec);
        { std::ofstream out(jn_dir / "target" / "junk.tmp"); out << "junk"; }
        { std::ofstream out(jn_dir / "outside" / "precious.txt"); out << "keep"; }
        const std::string mk = "cmd /c mklink /J \"" + jn_link.string() + "\" \"" +
                               (jn_dir / "outside").string() + "\" >nul";
        CHECK(std::system(mk.c_str()) == 0);
        CHECK(hb::is_link(jn_link));
        CHECK(!hb::is_link(jn_dir / "target"));

        hb::disk::CleanupTarget jn_target{};
        jn_target.paths = {jn_dir / "target"};
        CHECK(hb::disk::preview_cleanup_target(jn_target, 10).size() == 1);
        std::vector<hb::disk::CleanupTarget> jn_list{jn_target};
        hb::disk::analyze_cleanup_targets(jn_list);
        CHECK(jn_list[0].file_count == 1);
        for (const auto& a : hb::disk::find_empty_and_dev_artifacts(jn_dir / "target", 50)) {
            CHECK(a.kind != "node_modules");
        }
        CHECK(hb::disk::clean_target(jn_target).files_removed == 1);
        CHECK(std::filesystem::exists(jn_dir / "outside" / "precious.txt", snap_ec));
        CHECK(std::filesystem::remove(jn_link, snap_ec));
        CHECK(std::filesystem::exists(jn_dir / "outside" / "precious.txt", snap_ec));
        std::filesystem::remove_all(jn_dir, snap_ec);
#endif
    }

    std::cout << "All hb_sweep_tests passed.\n";
    return 0;
}
