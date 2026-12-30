#include "hb/disk/analysis.hpp"
#include "hb/files.hpp"
#include "hb/disk/cleanup.hpp"
#include "hb/disk/scanner.hpp"
#include "hb/disk/startup.hpp"
#include "hb/disk/triage.hpp"
#include "hb/portable.hpp"
#include "hb/version.hpp"

#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>

namespace {

const char* method_label(hb::disk::ScanMethod m) {
    switch (m) {
        case hb::disk::ScanMethod::NtfsMft: return "NTFS MFT";
        case hb::disk::ScanMethod::Win32Fast: return "Win32 Fast";
        case hb::disk::ScanMethod::StdFs: return "StdFS";
    }
    return "Unknown";
}

} // namespace

int main(int argc, char** argv) {
    constexpr const char* kAppName = "Sweep";
    constexpr const char* kVersion = hb::kVersion;

    const bool portable = hb::is_portable_mode(argc, argv);
    bool show_top_files = false;
    bool show_extensions = false;
    bool show_duplicates = false;
    bool cleanup_preview = false;
    bool show_startup = false;
    std::string triage_path;
    std::string target_path;

    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) {
            continue;
        }
        const std::string_view arg(argv[i]);
        if (arg == "--version") {
            std::cout << "HazardBytes " << kAppName << " v" << kVersion << '\n';
            return 0;
        }
        if (arg == "--portable") {
            continue;
        }
        if (arg == "--top-files") {
            show_top_files = true;
            continue;
        }
        if (arg == "--extensions") {
            show_extensions = true;
            continue;
        }
        if (arg == "--duplicates") {
            show_duplicates = true;
            continue;
        }
        if (arg == "--cleanup-preview") {
            cleanup_preview = true;
            continue;
        }
        if (arg == "--startup") {
            show_startup = true;
            continue;
        }
        if (arg == "--triage" && i + 1 < argc) {
            triage_path = argv[++i];
            continue;
        }
        if (!arg.empty() && arg.front() != '-') {
            target_path = std::string(arg);
        }
    }

    const auto config_dir = hb::resolve_config_dir(kAppName, portable);
    std::cout << "HazardBytes " << kAppName << " v" << kVersion << '\n'
              << "Mode:       " << (portable ? "Portable" : "Installed") << '\n'
              << "Config Dir: " << hb::path_utf8(config_dir) << '\n';

    if (!triage_path.empty()) {
        const std::filesystem::path p(triage_path);
        std::error_code ec;
        const auto sz = std::filesystem::file_size(p, ec);
        std::cout << "\nOffline File Triage:\n"
                  << "  Path:      " << triage_path << '\n';
        if (ec) {
            std::cerr << "  Error:     File not found or unreadable.\n";
            return 1;
        }
        const auto sig = hb::disk::verify_authenticode_offline(p);
        const std::string sha = hb::disk::sha256_file_hex(p);
        std::cout << "  Size:      " << hb::format_bytes(sz) << " (" << sz << " bytes)\n"
                  << "  Protected: " << (hb::disk::is_protected_system_path(triage_path) ? "Yes" : "No") << '\n'
                  << "  Signature: " << hb::disk::signature_status_name(sig.status);
        if (!sig.signer.empty()) {
            std::cout << " - " << sig.signer;
        }
        std::cout << '\n';
        if (!sig.detail.empty()) {
            std::cout << "  Detail:    " << sig.detail << '\n';
        }
        std::cout << "  SHA-256:   " << (sha.empty() ? "(failed)" : sha) << '\n';
        return 0;
    }

    if (show_startup) {
        std::cout << "\nStartup & Autorun Entries (read-only, offline signature verification):\n";
        auto entries = hb::disk::enumerate_startup_entries(false);
        hb::disk::verify_startup_signatures(entries);
        std::size_t enabled_cnt = 0;
        std::size_t unsigned_cnt = 0;
        std::size_t missing_cnt = 0;
        for (const auto& e : entries) {
            if (e.enabled) ++enabled_cnt;
            if (!e.target_exists) ++missing_cnt;
            if (e.signature.status == hb::disk::SignatureStatus::Unsigned) ++unsigned_cnt;
            std::string sig_label = !e.target_exists
                                        ? "MISSING"
                                        : hb::disk::signature_status_name(e.signature.status);
            if (!e.signature.signer.empty()) {
                sig_label += " - " + e.signature.signer;
            }
            std::cout << "  " << (e.enabled ? "[ON ] " : "[OFF] ")
                      << std::setw(18) << std::left << hb::disk::startup_source_name(e.source)
                      << "  " << std::setw(26) << e.name.substr(0, 26)
                      << "  " << sig_label;
            if (e.suspicious_location) {
                std::cout << " [SUSPICIOUS]";
            }
            std::cout << '\n';
        }
        std::cout << "\n  Total: " << entries.size()
                  << "  |  Enabled: " << enabled_cnt
                  << "  |  Unsigned: " << unsigned_cnt
                  << "  |  Missing: " << missing_cnt << '\n';
        return 0;
    }

    if (cleanup_preview) {
        std::cout << "\nSafe Cleanup Preview (read-only, nothing deleted):\n";
        auto targets = hb::disk::discover_cleanup_targets();
        hb::disk::analyze_cleanup_targets(targets);
        std::uint64_t total_default = 0;
        std::uint64_t total_all = 0;
        for (const auto& t : targets) {
            total_all += t.total_bytes;
            if (t.default_selected) total_default += t.total_bytes;
            std::cout << "  " << (t.default_selected ? "[*] " : "[ ] ")
                      << std::setw(30) << std::left << t.name << std::right
                      << std::setw(10) << hb::format_bytes(t.total_bytes)
                      << "  (" << t.file_count << " items)\n";
        }
        std::cout << "\n  Default safe total: " << hb::format_bytes(total_default)
                  << "  |  All incl. opt-in: " << hb::format_bytes(total_all) << '\n';
        return 0;
    }

    if (target_path.empty()) {
        std::cout << "\nDetected Drives:\n";
        for (const auto& d : hb::disk::list_drives()) {
            std::cout << "  " << d.root;
            if (!d.label.empty()) {
                std::cout << " (" << d.label << ")";
            }
            std::cout << "  " << hb::format_bytes(d.free_bytes) << " free / "
                      << hb::format_bytes(d.total_bytes) << '\n';
        }
        return 0;
    }

    std::cout << "\nScanning: " << target_path << "...\n";
    hb::disk::ScanTree tree = hb::disk::scan_sync(target_path);
    if (tree.nodes.empty()) {
        std::cerr << "Failed to scan path.\n";
        return 1;
    }

    const auto& root = tree.nodes[0];
    std::cout << "Method:     " << method_label(tree.method) << '\n'
              << "Elapsed:    " << std::fixed << std::setprecision(3) << tree.elapsed_sec << " s\n"
              << "Total Size: " << hb::format_bytes(root.size) << '\n'
              << "Files:      " << root.file_count << '\n'
              << "Folders:    " << root.dir_count << '\n'
              << "Errors:     " << tree.error_count << "\n\n"
              << "Top Items:\n";

    auto children = tree.children_of(0);
    const std::size_t limit = std::min<std::size_t>(children.size(), 10);
    for (std::size_t i = 0; i < limit; ++i) {
        const auto& node = tree.nodes[children[i]];
        const double pct = root.size > 0
                               ? (100.0 * static_cast<double>(node.size) / static_cast<double>(root.size))
                               : 0.0;
        std::cout << "  " << std::setw(9) << hb::format_bytes(node.size)
                  << " (" << std::setw(5) << std::fixed << std::setprecision(1) << pct << "%)  "
                  << (node.is_dir() ? "[D] " : "[F] ")
                  << tree.name_of(children[i]) << '\n';
    }

    if (show_top_files) {
        std::cout << "\nTop Largest Files:\n";
        const auto top = hb::disk::compute_top_files(tree, 0, 10);
        for (const auto& fe : top) {
            std::cout << "  " << std::setw(9) << hb::format_bytes(fe.size)
                      << "  " << hb::disk::format_unix_date(fe.mtime_unix)
                      << "  " << tree.full_path(fe.node_id) << '\n';
        }
    }

    if (show_extensions) {
        std::cout << "\nFile Types:\n";
        const auto exts = hb::disk::compute_extension_stats(tree, 0);
        const std::size_t el = std::min<std::size_t>(exts.size(), 10);
        for (std::size_t i = 0; i < el; ++i) {
            const double pct = root.size > 0
                                   ? (100.0 * static_cast<double>(exts[i].total_bytes) / static_cast<double>(root.size))
                                   : 0.0;
            std::cout << "  " << std::setw(10) << std::left << exts[i].ext << std::right
                      << std::setw(9) << hb::format_bytes(exts[i].total_bytes)
                      << " (" << std::setw(5) << std::fixed << std::setprecision(1) << pct << "%)  "
                      << exts[i].file_count << " files\n";
        }
    }

    if (show_duplicates) {
        std::cout << "\nDuplicate Groups (>= 1 MB):\n";
        const auto groups = hb::disk::find_duplicates_sync(tree, 0, 1024ULL * 1024ULL);
        if (groups.empty()) {
            std::cout << "  None found.\n";
        } else {
            const std::size_t gl = std::min<std::size_t>(groups.size(), 10);
            for (std::size_t i = 0; i < gl; ++i) {
                const auto& g = groups[i];
                std::cout << "  [" << g.sha256_hex.substr(0, 12) << "...] "
                          << hb::format_bytes(g.file_size) << " x " << g.node_ids.size()
                          << " (reclaimable: " << hb::format_bytes(g.wasted_bytes()) << ")\n";
                for (std::uint32_t id : g.node_ids) {
                    std::cout << "      " << tree.full_path(id) << '\n';
                }
            }
        }
    }

    return 0;
}
