#include "hb/toolbox/catalog.hpp"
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

std::vector<AppCatalogEntry> default_catalog() {
    return {
        AppCatalogEntry{
            "sweep",
            "HazardBytes Sweep",
            hb::kVersion,
            "Fast NTFS MFT disk analyzer, treemap, stale/top files, SHA-256 duplicates, safe cache cleanup, startup auditor & offline file triage.",
            "hb_sweep.exe",
            {},
            "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_sweep.exe",
            "",
            4923904,
            false,
        },
        AppCatalogEntry{
            "pdf_reader",
            "HazardBytes PDF",
            hb::kVersion,
            "Fast PDFium-backed viewer & construction-doc markup tool: copy/paste sections, Split/Diff, Cloud, Measure, stamps, search & bookmarks.",
            "hb_pdf.exe",
            {"pdfium.dll"},
            "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_pdf.exe",
            "",
            4630016 + 7876608,
            false,
        },
        AppCatalogEntry{
            "convert",
            "HazardBytes Convert",
            hb::kVersion,
            "Offline batch image resizer, compressor & format converter (JPG/PNG/BMP) - strips all GPS/EXIF metadata automatically.",
            "hb_convert.exe",
            {},
            "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_convert.exe",
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "pad",
            "HazardBytes Pad",
            hb::kVersion,
            "Fast offline plain-text/Markdown scratchpad with reusable RFI, punch-list & field-verification snippet templates.",
            "hb_pad.exe",
            {},
            "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_pad.exe",
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "drop",
            "HazardBytes Drop",
            hb::kVersion,
            "Zero-account LAN-only file & clipboard transfer over TCP with shared PIN authentication and SHA-256 verification.",
            "hb_drop.exe",
            {},
            "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_drop.exe",
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "capture",
            "HazardBytes Capture",
            hb::kVersion,
            "Fast offline screenshot snip, annotate & redact tool: arrows, boxes, highlights, step pins, text, pixelate & blur.",
            "hb_capture.exe",
            {},
            "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_capture.exe",
            "",
            0,
            false,
        },
        AppCatalogEntry{
            "view",
            "HazardBytes View",
            hb::kVersion,
            "Instant native C++ image viewer with async folder indexing, prev/next prefetch, side-by-side Compare & EXIF info.",
            "hb_view.exe",
            {},
            "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_view.exe",
            "",
            0,
            false,
        },
    };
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
    if (const char* local = std::getenv("LOCALAPPDATA"); local != nullptr && *local != '\0') {
        return std::filesystem::path(local) / "HazardBytes" / "apps" / std::filesystem::path(app_id);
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

    const std::filesystem::path exe_dest = dest_dir / app.exe_name;
    res = download_file_verified(app.download_url, exe_dest, exe_sha, cancel_flag, progress);
    if (!res.ok) {
        return res;
    }

    // Download every companion runtime dependency (e.g. pdfium.dll) into the same folder.
    std::vector<std::filesystem::path> fetched_deps;
    for (const std::string& dep : app.extra_files) {
        const std::string dep_url = derive_sibling_url(app.download_url, dep);
        const std::string dep_sha = expected_for(dep, {});
        if (strict_sha256 && is_remote_http && dep_sha.empty()) {
            std::error_code ec;
            std::filesystem::remove(exe_dest, ec);
            for (const auto& prev : fetched_deps) std::filesystem::remove(prev, ec);
            DownloadResult fail{};
            fail.error = "Refused unverified dependency " + dep + " (missing SHA-256 entry).";
            return fail;
        }
        const std::filesystem::path dep_dest = dest_dir / dep;
        const DownloadResult dep_res = download_file_verified(dep_url, dep_dest, dep_sha, cancel_flag, progress);
        if (!dep_res.ok) {
            std::error_code ec;
            std::filesystem::remove(exe_dest, ec);
            for (const auto& prev : fetched_deps) {
                std::filesystem::remove(prev, ec);
            }
            DownloadResult fail{};
            fail.error = "Failed to fetch dependency " + dep + ": " + dep_res.error;
            return fail;
        }
        fetched_deps.push_back(dep_dest);
    }

    return res;
}

UsbKitResult export_offline_usb_kit(const std::vector<AppCatalogEntry>& catalog,
                                    const std::filesystem::path& toolbox_exe,
                                    const std::filesystem::path& toolbox_dir,
                                    bool portable,
                                    const std::filesystem::path& custom_repo_dir,
                                    const std::filesystem::path& dest_dir) {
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

    res.ok = res.files_copied > 1;
    if (!res.ok) res.error = "No ready suite executables found to export.";
    return res;
}

VerifyState verify_local_manifest(const std::filesystem::path& exe_path,
                                  const std::unordered_map<std::string, std::string>& sums) {
    if (exe_path.empty() || !file_exists(exe_path) || sums.empty()) {
        return VerifyState::Unchecked;
    }
    const std::string fname = exe_path.filename().string();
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
    const std::string src = using_local ? source_exe_or_empty.string() : url_fallback;
    if (src.empty()) {
        std::filesystem::remove_all(stage_dir, ec);
        res.cleaned_up = true;
        res.error = "No local executable or download URL configured for " + app.name + ".";
        return res;
    }

    const std::filesystem::path staged_exe = stage_dir / app.exe_name;
    const auto dl = download_file_verified(src, staged_exe, expected_sha256, cancel_flag, progress);
    if (!dl.ok) {
        std::filesystem::remove_all(stage_dir, ec);
        res.cleaned_up = true;
        res.error = dl.error;
        return res;
    }

    // Stage companion dependencies (e.g. pdfium.dll) alongside the ephemeral executable.
    for (const std::string& dep : app.extra_files) {
        const std::string dep_src = using_local
                                        ? (source_exe_or_empty.parent_path() / dep).string()
                                        : derive_sibling_url(src, dep);
        const auto dep_dl = download_file_verified(dep_src, stage_dir / dep, {}, cancel_flag, progress);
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
