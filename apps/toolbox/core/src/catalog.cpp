#include "hb/toolbox/catalog.hpp"
#include "hb/files.hpp"
#include "hb/hash.hpp"
#include "hb/portable.hpp"
#include "hb/version.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace hb::toolbox {
namespace {

#ifdef _WIN32
std::wstring utf8_to_wide(std::string_view str) {
    if (str.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), out.data(), needed);
    return out;
}
#endif

bool file_exists(const std::filesystem::path& p) {
    if (p.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(p, ec) && !ec;
}

} // namespace

std::string release_asset_url(std::string_view tag, std::string_view filename) {
    return "https://github.com/JustinANelson/HazardBytes/releases/download/" + std::string(tag) + "/" +
           std::string(filename);
}

std::vector<AppCatalogEntry> catalog_for_release(std::vector<AppCatalogEntry> catalog, std::string_view tag) {
    for (auto& app : catalog) {
        app.download_url = release_asset_url(tag, app.exe_name);
    }
    return catalog;
}

std::vector<AppCatalogEntry> default_catalog() {
    return {
        AppCatalogEntry{
            "sweep",
            "HazardBytes Sweep",
            hb::kVersion,
            "NTFS disk analyzer, treemap, SHA-256 duplicates, safe cache cleanup, startup audit & file triage.",
            "hb_sweep.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_sweep.exe"),
            "",
            4923904,
            false,
        },
        AppCatalogEntry{
            "pdf_reader",
            "HazardBytes PDF",
            hb::kVersion,
            "PDFium viewer & AEC markup: copy/paste, Split/Diff, Cloud, Measure, stamps, Flatten & bookmarks.",
            "hb_pdf.exe",
            {"pdfium.dll"},
            release_asset_url(std::string("v") + hb::kVersion, "hb_pdf.exe"),
            "",
            4630016 + 7876608,
            false,
        },
        AppCatalogEntry{
            "convert",
            "HazardBytes Convert",
            hb::kVersion,
            "Multi-threaded batch image resizer, rename, adjust, EXIF strip & Image-to-PDF (JPG/PNG/BMP).",
            "hb_convert.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_convert.exe"),
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "pad",
            "HazardBytes Pad",
            hb::kVersion,
            "Offline Markdown scratchpad with live split preview, [[wiki links]], tags, checklists & snippets.",
            "hb_pad.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_pad.exe"),
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "capture",
            "HazardBytes Capture",
            hb::kVersion,
            "Offline screenshot snip, annotate & redact: arrows, boxes, highlights, step pins, pixelate & blur.",
            "hb_capture.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_capture.exe"),
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "view",
            "HazardBytes View",
            hb::kVersion,
            "Instant native C++ image viewer with async folder scan, prefetch, Compare & EXIF info.",
            "hb_view.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_view.exe"),
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "net",
            "HazardBytes Net",
            hb::kVersion,
            "Offline LAN scanner (ARP+ICMP), OUI lookup, TCP port probe, ping sparkline, active connections & WoL.",
            "hb_net.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_net.exe"),
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "deck",
            "HazardBytes Deck",
            hb::kVersion,
            "Homelab & project control deck: 1-click SSH/RDP/Web/SMB/Folder launch, live health checks, WoL & snippets.",
            "hb_deck.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_deck.exe"),
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "log",
            "HazardBytes Log",
            hb::kVersion,
            "Instant multi-GB log viewer & live tail with color highlights, regex filtering, bookmarks & JSON pretty-print.",
            "hb_log.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_log.exe"),
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "serial",
            "HazardBytes Serial",
            hb::kVersion,
            "Modern auto-reconnecting COM/serial console with timestamps, ASCII/Hex view, DTR/RTS & saved macros.",
            "hb_serial.exe",
            {},
            release_asset_url(std::string("v") + hb::kVersion, "hb_serial.exe"),
            "",
            0,
            false,
        },
    };
}

std::vector<RecommendedAppEntry> default_recommended_apps() {
    return {
        {"7zip", "7-Zip", "Files & Archive",
         "Tiny, native, commercially free archiver covering 30+ formats.",
         "7zip.7zip", "https://www.7-zip.org/",
         {"7zFM.exe", "7z.exe"}, {"7-Zip"}},
        {"everything", "Everything", "Files & Archive",
         "Instant NTFS filename search with unmatched speed & footprint.",
         "voidtools.Everything", "https://www.voidtools.com/",
         {"Everything.exe"}, {"Everything"}},
        {"hxd", "HxD", "Files & Archive",
         "Fast, native, commercially free hex & disk editor.",
         "MHNexus.HxD", "https://mh-nexus.de/en/hxd/",
         {"HxD.exe", "HxD64.exe"}, {"HxD"}},
        {"wt", "Windows Terminal", "Homelab & Dev",
         "GPU-accelerated native terminal & OpenSSH host (used by Deck).",
         "Microsoft.WindowsTerminal", "https://github.com/microsoft/terminal",
         {"wt.exe"}, {}},
        {"winscp", "WinSCP", "Homelab & Dev",
         "Open-source, portable SFTP / SCP / FTP client for homelab servers.",
         "WinSCP.WinSCP", "https://winscp.net/",
         {"WinSCP.exe"}, {"WinSCP"}},
        {"devtoys", "DevToys", "Homelab & Dev",
         "Offline Swiss Army knife for JSON, Base64, JWT, Cron, Regex & hashes.",
         "DevToys-app.DevToys", "https://devtoys.app/",
         {"DevToys.exe"}, {"DevToys"}},
        {"heidisql", "HeidiSQL", "Homelab & Dev",
         "Tiny, native, portable SQL client (MySQL, Postgres, SQLite, MSSQL).",
         "HeidiSQL.HeidiSQL", "https://www.heidisql.com/",
         {"heidisql.exe"}, {"HeidiSQL"}},
        {"bruno", "Bruno", "Homelab & Dev",
         "Local-first, Git-friendly API client replacing Postman/Insomnia.",
         "Bruno.Bruno", "https://www.usebruno.com/",
         {"Bruno.exe"}, {"Bruno"}},
        {"keepassxc", "KeePassXC", "Security & Sync",
         "Audited offline password vault - we never roll custom crypto vaults.",
         "KeePassXCTeam.KeePassXC", "https://keepassxc.org/",
         {"KeePassXC.exe"}, {"KeePassXC"}},
        {"syncthing", "Syncthing", "Security & Sync",
         "Decentralized open-source continuous folder sync across devices.",
         "Syncthing.Syncthing", "https://syncthing.net/",
         {"syncthing.exe"}, {"Syncthing"}},
        {"tailscale", "Tailscale", "Security & Sync",
         "Zero-config WireGuard mesh VPN for secure remote homelab access.",
         "Tailscale.Tailscale", "https://tailscale.com/",
         {"tailscale-ipn.exe", "tailscale.exe"}, {"Tailscale"}},
        {"localsend", "LocalSend", "Security & Sync",
         "Open-source encrypted LAN file & text sharing across PC, Mac, Linux & phones.",
         "LocalSend.LocalSend", "https://localsend.org/",
         {"localsend_app.exe", "LocalSend.exe"}, {"LocalSend"}},
        {"mpv", "mpv", "Media",
         "Minimal, hardware-accelerated open-source media player.",
         "shinchiro.mpv", "https://mpv.io/",
         {"mpv.exe"}, {"mpv"}},
        {"losslesscut", "LosslessCut", "Media",
         "Fast lossless video/audio trimming & remuxing without re-encoding.",
         "mifi.LosslessCut", "https://github.com/mifi/lossless-cut",
         {"LosslessCut.exe"}, {"LosslessCut"}},
        {"ffmpeg", "FFmpeg", "Media",
         "The standard open-source media transcoding & inspection CLI.",
         "Gyan.FFmpeg", "https://ffmpeg.org/",
         {"ffmpeg.exe"}, {"ffmpeg", "FFmpeg\\bin"}},
    };
}

std::filesystem::path detect_recommended_app_exe(const RecommendedAppEntry& app,
                                                 const std::filesystem::path& toolbox_dir,
                                                 const std::filesystem::path& custom_repo_dir,
                                                 const std::filesystem::path& linked_override) {
    if (!linked_override.empty() && file_exists(linked_override)) {
        return linked_override;
    }

    auto check_dir = [&](const std::filesystem::path& dir) -> std::filesystem::path {
        if (dir.empty()) return {};
        for (const auto& exe : app.exe_candidates) {
            const auto p = dir / exe;
            if (file_exists(p)) return p;
        }
        return {};
    };

    if (auto p = check_dir(custom_repo_dir); !p.empty()) return p;
    if (auto p = check_dir(toolbox_dir); !p.empty()) return p;
    if (auto p = check_dir(toolbox_dir / "tools"); !p.empty()) return p;
    if (auto p = check_dir(toolbox_dir / "custom_tools"); !p.empty()) return p;

#ifdef _WIN32
    std::vector<std::filesystem::path> roots;
    auto push_env = [&](const char* var, const char* suffix = nullptr) {
        if (auto r = hb::env_path(var); !r.empty()) {
            if (suffix && *suffix) r /= suffix;
            roots.push_back(std::move(r));
        }
    };
    push_env("ProgramFiles");
    push_env("ProgramFiles(x86)");
    push_env("LOCALAPPDATA", "Programs");
    push_env("LOCALAPPDATA", "Microsoft\\WindowsApps");

    for (const auto& root : roots) {
        if (auto p = check_dir(root); !p.empty()) return p;
        for (const auto& sub : app.known_subdirs) {
            if (auto p = check_dir(root / sub); !p.empty()) return p;
        }
    }

    for (const auto& exe : app.exe_candidates) {
        const std::wstring wexe = utf8_to_wide(exe);
        wchar_t found[MAX_PATH]{};
        if (SearchPathW(nullptr, wexe.c_str(), nullptr, MAX_PATH, found, nullptr) > 0) {
            return std::filesystem::path(found);
        }
    }
#endif
    return {};
}

std::string derive_sibling_url(std::string_view base_url, std::string_view filename) {
    const std::size_t slash = base_url.find_last_of("/\\");
    if (slash == std::string_view::npos) {
        return std::string(filename);
    }
    std::string out(base_url.substr(0, slash + 1));
    out.append(filename.data(), filename.size());
    return out;
}

std::filesystem::path managed_app_dir(const std::string& app_id, bool portable) {
    if (portable) {
        return hb::get_executable_dir() / "apps" / std::filesystem::path(app_id);
    }
#ifdef _WIN32
    if (const auto local = hb::env_path("LOCALAPPDATA"); !local.empty()) {
        return local / "HazardBytes" / "apps" / std::filesystem::path(app_id);
    }
#endif
    return hb::get_executable_dir() / "apps" / std::filesystem::path(app_id);
}

std::filesystem::path find_local_app_exe(const AppCatalogEntry& app,
                                         const std::filesystem::path& toolbox_dir,
                                         bool portable,
                                         const std::filesystem::path& custom_repo_dir) {
    if (app.exe_name.empty()) {
        return {};
    }
    const std::filesystem::path exe(app.exe_name);
    const std::vector<std::filesystem::path> candidates = {
        custom_repo_dir.empty() ? std::filesystem::path{} : (custom_repo_dir / exe),
        toolbox_dir / exe,
        managed_app_dir(app.id, portable) / exe,
        toolbox_dir.parent_path() / std::filesystem::path(app.id) / exe, // monorepo build tree
    };

    for (const auto& c : candidates) {
        if (file_exists(c)) {
            return c;
        }
    }
    return {};
}

DownloadResult download_app_with_deps(const AppCatalogEntry& app,
                                      const std::filesystem::path& dest_dir,
                                      std::atomic<bool>* cancel_flag,
                                      DownloadProgress* progress,
                                      bool strict_sha256) {
    DownloadResult res{};
    if (app.download_url.empty() || app.exe_name.empty()) {
        res.error = "No download URL configured for " + app.name + ".";
        return res;
    }

    const bool is_remote_http = (app.download_url.rfind("http://", 0) == 0 ||
                                 app.download_url.rfind("https://", 0) == 0);

    // Fetch sibling SHA256SUMS.txt manifest when available to verify exe AND companion DLLs.
    const auto sums = fetch_sha256sums(derive_sibling_url(app.download_url, "SHA256SUMS.txt"));
    auto expected_for = [&](const std::string& filename, const std::string& fallback_sha) -> std::string {
        if (!fallback_sha.empty()) return fallback_sha;
        const auto it = sums.find(filename);
        return it != sums.end() ? it->second : std::string{};
    };

    const std::string exe_sha = expected_for(app.exe_name, app.sha256);
    if (strict_sha256 && is_remote_http && exe_sha.empty()) {
        res.error = "Refused unverified remote download (missing SHA-256 entry in SHA256SUMS.txt).";
        return res;
    }

    for (const std::string& dep : app.extra_files) {
        if (strict_sha256 && is_remote_http && expected_for(dep, {}).empty()) {
            res.error = "Refused unverified dependency " + dep + " (missing SHA-256 entry).";
            return res;
        }
    }

    // Stage and verify every file before touching dest_dir, so a failed update never
    // damages an app that is already installed.
    std::vector<std::string> files{app.exe_name};
    files.insert(files.end(), app.extra_files.begin(), app.extra_files.end());

    const std::filesystem::path stage = dest_dir / ".hb_staging";
    auto backup_of = [&](const std::string& f) { return stage / (f + ".bak"); };
    auto drop_stage = [&]() {
        std::error_code rm_ec;
        for (const std::string& f : files) std::filesystem::remove(stage / f, rm_ec);
        std::filesystem::remove(stage, rm_ec); // only succeeds when empty
    };

    for (const std::string& f : files) {
        const bool is_exe = (f == app.exe_name);
        const DownloadResult dl = download_file_verified(
            is_exe ? app.download_url : derive_sibling_url(app.download_url, f),
            stage / f, is_exe ? exe_sha : expected_for(f, {}), cancel_flag, progress);
        if (!dl.ok) {
            drop_stage();
            DownloadResult fail{};
            fail.error = is_exe ? dl.error : "Failed to fetch dependency " + f + ": " + dl.error;
            return fail;
        }
        if (is_exe) res = dl;
    }

    // Swap the new files in, keeping the old ones until every file has been replaced.
    std::vector<std::string> swapped;
    for (const std::string& f : files) {
        const std::filesystem::path dest = dest_dir / f;
        std::error_code ec;
        if (file_exists(dest)) std::filesystem::rename(dest, backup_of(f), ec);
        if (!ec) {
            std::filesystem::rename(stage / f, dest, ec);
            if (ec && file_exists(backup_of(f))) {
                std::error_code undo_ec;
                std::filesystem::rename(backup_of(f), dest, undo_ec);
            }
        }
        if (ec) {
            const std::string reason = ec.message();
            for (const std::string& done : swapped) {
                std::error_code undo_ec;
                std::filesystem::remove(dest_dir / done, undo_ec);
                if (file_exists(backup_of(done))) {
                    std::filesystem::rename(backup_of(done), dest_dir / done, undo_ec);
                }
            }
            drop_stage();
            DownloadResult fail{};
            fail.error = "Could not replace " + f + " (is the app still running?): " + reason;
            return fail;
        }
        swapped.push_back(f);
    }
    for (const std::string& f : files) {
        std::error_code ec;
        std::filesystem::remove(backup_of(f), ec);
    }
    drop_stage();
    return res;
}

UsbKitResult export_offline_usb_kit(const std::vector<AppCatalogEntry>& catalog,
                                    const std::filesystem::path& toolbox_exe,
                                    const std::filesystem::path& toolbox_dir,
                                    bool portable,
                                    const std::filesystem::path& custom_repo_dir,
                                    const std::filesystem::path& dest_dir,
                                    const std::vector<std::filesystem::path>& extra_portable_exes) {
    UsbKitResult res{};
    if (dest_dir.empty()) {
        res.error = "No destination folder chosen.";
        return res;
    }
    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        res.error = "Unable to create USB kit folder: " + ec.message();
        return res;
    }

    // Write portable.flag so every exe launched from the kit stays strictly portable.
    {
        std::ofstream flag(dest_dir / "portable.flag", std::ios::binary | std::ios::trunc);
        if (flag) {
            flag << "HazardBytes Portable USB Kit\n";
            ++res.files_copied;
        }
    }

    if (!toolbox_exe.empty() && file_exists(toolbox_exe)) {
        std::filesystem::copy_file(toolbox_exe, dest_dir / toolbox_exe.filename(),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (!ec) ++res.files_copied;
        ec.clear();
    }

    for (const auto& entry : catalog) {
        const auto local_exe = find_local_app_exe(entry, toolbox_dir, portable, custom_repo_dir);
        if (local_exe.empty()) continue;
        std::filesystem::copy_file(local_exe, dest_dir / entry.exe_name,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (!ec) ++res.files_copied;
        ec.clear();
        for (const auto& dep : entry.extra_files) {
            const auto dep_src = local_exe.parent_path() / dep;
            if (file_exists(dep_src)) {
                std::filesystem::copy_file(dep_src, dest_dir / dep,
                                           std::filesystem::copy_options::overwrite_existing, ec);
                if (!ec) ++res.files_copied;
                ec.clear();
            }
        }
    }

    for (const auto& extra : extra_portable_exes) {
        if (!file_exists(extra)) continue;
        const auto tools_dir = dest_dir / "tools";
        std::filesystem::create_directories(tools_dir, ec);
        std::filesystem::copy_file(extra, tools_dir / extra.filename(),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (!ec) ++res.files_copied;
        ec.clear();
    }

    res.ok = res.files_copied > 1;
    if (!res.ok) res.error = "No ready suite executables found to export.";
    return res;
}

VerifyState verify_local_manifest(const std::filesystem::path& exe_path,
                                  const std::unordered_map<std::string, std::string>& sums) {
    if (exe_path.empty() || !file_exists(exe_path) || sums.empty()) {
        return VerifyState::Unchecked;
    }
    const std::string fname = hb::path_utf8(exe_path.filename());
    const auto it = sums.find(fname);
    if (it == sums.end() || it->second.empty()) {
        return VerifyState::Unchecked;
    }
    const std::string actual = hb::sha256_file_hex(exe_path);
    if (actual.empty()) return VerifyState::Unchecked;
    auto lower = [](std::string s) {
        for (char& c : s) {
            if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
        }
        return s;
    };
    return (lower(actual) == lower(it->second)) ? VerifyState::Verified : VerifyState::Mismatch;
}

std::string read_exe_product_version(const std::filesystem::path& exe_path) {
#ifdef _WIN32
    if (exe_path.empty() || !file_exists(exe_path)) return {};
    const std::wstring wpath = exe_path.wstring();
    DWORD handle = 0;
    const DWORD ver_sz = GetFileVersionInfoSizeW(wpath.c_str(), &handle);
    if (ver_sz == 0) return {};
    std::vector<std::uint8_t> buf(ver_sz);
    if (!GetFileVersionInfoW(wpath.c_str(), handle, ver_sz, buf.data())) return {};

    struct LangCodePage { WORD lang; WORD cp; };
    LangCodePage* trans = nullptr;
    UINT trans_len = 0;
    wchar_t subblock[128]{};
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation",
                       reinterpret_cast<LPVOID*>(&trans), &trans_len) &&
        trans_len >= sizeof(LangCodePage)) {
        std::swprintf(subblock, std::size(subblock),
                      L"\\StringFileInfo\\%04x%04x\\ProductVersion",
                      trans[0].lang, trans[0].cp);
    } else {
        std::swprintf(subblock, std::size(subblock),
                      L"\\StringFileInfo\\040904B0\\ProductVersion");
    }

    wchar_t* val = nullptr;
    UINT val_len = 0;
    if (!VerQueryValueW(buf.data(), subblock, reinterpret_cast<LPVOID*>(&val), &val_len) ||
        val == nullptr || val_len == 0) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, val, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, val, -1, out.data(), needed, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
#else
    (void)exe_path;
    return {};
#endif
}

void cleanup_stale_old_binary(const std::filesystem::path& current_exe) {
    if (current_exe.empty()) return;
    std::filesystem::path old_path = current_exe;
    old_path += ".old";
    std::error_code ec;
    if (std::filesystem::exists(old_path, ec)) {
        std::filesystem::remove(old_path, ec);
    }
}

bool self_update_executable(const std::filesystem::path& current_exe,
                            const std::string& download_url,
                            std::string_view expected_sha256,
                            std::string* error_out) {
#ifdef _WIN32
    if (current_exe.empty() || download_url.empty()) {
        if (error_out) *error_out = "Missing executable path or download URL.";
        return false;
    }
    const bool is_http = (download_url.rfind("http://", 0) == 0 || download_url.rfind("https://", 0) == 0);
    if (is_http && expected_sha256.empty()) {
        if (error_out) *error_out = "Refused unverified self-update (missing SHA-256).";
        return false;
    }

    std::filesystem::path staged = current_exe;
    staged += ".new";
    const auto dl = download_file_verified(download_url, staged, expected_sha256);
    if (!dl.ok) {
        if (error_out) *error_out = dl.error;
        return false;
    }

    std::filesystem::path backup = current_exe;
    backup += ".old";
    std::error_code ec;
    std::filesystem::remove(backup, ec);
    if (!MoveFileExW(current_exe.c_str(), backup.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(staged, ec);
        if (error_out) *error_out = "Could not move running executable aside.";
        return false;
    }
    if (!MoveFileExW(staged.c_str(), current_exe.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        MoveFileExW(backup.c_str(), current_exe.c_str(), MOVEFILE_REPLACE_EXISTING);
        std::filesystem::remove(staged, ec);
        if (error_out) *error_out = "Could not finalize new executable; rolled back.";
        return false;
    }
    return true;
#else
    (void)current_exe; (void)download_url; (void)expected_sha256;
    if (error_out) *error_out = "Self-update is Windows-only.";
    return false;
#endif
}

bool launch_process(const std::filesystem::path& exe_path,
                    const std::string& args,
                    bool wait_for_exit,
                    std::string* error_out) {
#ifdef _WIN32
    std::wstring cmdline = L"\"" + exe_path.wstring() + L"\"";
    if (!args.empty()) {
        cmdline.push_back(L' ');
        cmdline += utf8_to_wide(args);
    }
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::wstring work_dir = exe_path.parent_path().wstring();

    if (!CreateProcessW(
            exe_path.wstring().c_str(),
            cmd_buf.data(),
            nullptr,
            nullptr,
            FALSE,
            0,
            nullptr,
            work_dir.empty() ? nullptr : work_dir.c_str(),
            &si,
            &pi)) {
        if (error_out != nullptr) {
            *error_out = "CreateProcessW failed (error " + std::to_string(GetLastError()) + ").";
        }
        return false;
    }

    if (wait_for_exit) {
        WaitForSingleObject(pi.hProcess, INFINITE);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    (void)exe_path;
    (void)args;
    (void)wait_for_exit;
    if (error_out != nullptr) *error_out = "Process launch is Windows-only.";
    return false;
#endif
}

EphemeralRunResult run_once_ephemeral(const AppCatalogEntry& app,
                                      const std::filesystem::path& source_exe_or_empty,
                                      const std::string& url_fallback,
                                      std::string_view expected_sha256,
                                      const std::string& extra_args,
                                      std::atomic<bool>* cancel_flag,
                                      DownloadProgress* progress) {
    EphemeralRunResult res{};
    std::error_code ec;
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path stage_dir =
        std::filesystem::temp_directory_path(ec) / ("hb_runonce_" + app.id + "_" + std::to_string(ticks));
    if (ec) {
        res.error = "Unable to resolve temp directory.";
        return res;
    }
    std::filesystem::create_directories(stage_dir, ec);
    if (ec) {
        res.error = "Unable to create ephemeral staging folder.";
        return res;
    }

    const bool using_local = !source_exe_or_empty.empty();
    const std::string src = using_local ? hb::path_utf8(source_exe_or_empty) : url_fallback;
    if (src.empty()) {
        std::filesystem::remove_all(stage_dir, ec);
        res.cleaned_up = true;
        res.error = "No local executable or download URL configured for " + app.name + ".";
        return res;
    }

    // A downloaded program is about to run, so every file of it must match the published checksums.
    const bool remote = !using_local && (src.rfind("http://", 0) == 0 || src.rfind("https://", 0) == 0);
    const auto sums = remote ? fetch_sha256sums(derive_sibling_url(src, "SHA256SUMS.txt"))
                             : std::unordered_map<std::string, std::string>{};
    auto published = [&](const std::string& file) {
        const auto it = sums.find(file);
        return it != sums.end() ? it->second : std::string{};
    };
    const std::string exe_sha = !expected_sha256.empty() ? std::string(expected_sha256) : published(app.exe_name);
    std::string unverified = remote && exe_sha.empty() ? app.exe_name : std::string{};
    for (const std::string& dep : app.extra_files) {
        if (remote && unverified.empty() && published(dep).empty()) unverified = dep;
    }
    if (!unverified.empty()) {
        std::filesystem::remove_all(stage_dir, ec);
        res.cleaned_up = true;
        res.error = "Refused to run an unverified download (no published SHA-256 for " + unverified + ").";
        return res;
    }

    const std::filesystem::path staged_exe = stage_dir / app.exe_name;
    const auto dl = download_file_verified(src, staged_exe, exe_sha, cancel_flag, progress);
    if (!dl.ok) {
        std::filesystem::remove_all(stage_dir, ec);
        res.cleaned_up = true;
        res.error = dl.error;
        return res;
    }

    // Stage companion dependencies (e.g. pdfium.dll) alongside the ephemeral executable.
    for (const std::string& dep : app.extra_files) {
        const std::string dep_src = using_local
                                        ? hb::path_utf8((source_exe_or_empty.parent_path() / dep))
                                        : derive_sibling_url(src, dep);
        const auto dep_dl = download_file_verified(dep_src, stage_dir / dep, published(dep), cancel_flag, progress);
        if (!dep_dl.ok) {
            std::filesystem::remove_all(stage_dir, ec);
            res.cleaned_up = true;
            res.error = "Missing companion dependency " + dep + ": " + dep_dl.error;
            return res;
        }
    }

    const std::string launch_args = extra_args.empty() ? "--portable" : ("--portable " + extra_args);
    res.launched = launch_process(staged_exe, launch_args, true, &res.error);

    std::filesystem::remove_all(stage_dir, ec);
    res.cleaned_up = !std::filesystem::exists(stage_dir, ec);
    return res;
}

} // namespace hb::toolbox
