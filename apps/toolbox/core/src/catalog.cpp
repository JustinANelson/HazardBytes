#include "hb/toolbox/catalog.hpp"
#include "hb/portable.hpp"

#include <chrono>
#include <cstdlib>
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
            "0.4.0",
            "Fast NTFS MFT disk analyzer, treemap, stale/top files, SHA-256 duplicates, safe cache cleanup, startup auditor & offline file triage.",
            "hb_sweep.exe",
            "https://github.com/JustinANelson/HazardBytes/releases/latest/download/hb_sweep.exe",
            "",
            4919296,
            false,
        },
        AppCatalogEntry{
            "pdf_reader",
            "HazardBytes PDF Reader",
            "Planned",
            "Lightweight offline PDFium-backed reader with fast zoom/pan, rotate, merge, split, and clean annotations — zero cloud nags.",
            "hb_pdf.exe",
            "",
            "",
            0,
            true,
        },
    };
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

    const std::filesystem::path staged_exe = stage_dir / app.exe_name;
    const std::string src = !source_exe_or_empty.empty() ? source_exe_or_empty.string() : url_fallback;
    if (src.empty()) {
        std::filesystem::remove_all(stage_dir, ec);
        res.cleaned_up = true;
        res.error = "No local executable or download URL configured for " + app.name + ".";
        return res;
    }

    const auto dl = download_file_verified(src, staged_exe, expected_sha256, cancel_flag, progress);
    if (!dl.ok) {
        std::filesystem::remove_all(stage_dir, ec);
        res.cleaned_up = true;
        res.error = dl.error;
        return res;
    }

    const std::string launch_args = extra_args.empty() ? "--portable" : ("--portable " + extra_args);
    res.launched = launch_process(staged_exe, launch_args, true, &res.error);

    // Wait briefly / clean up the entire ephemeral directory including portable config.
    std::filesystem::remove_all(stage_dir, ec);
    res.cleaned_up = !std::filesystem::exists(stage_dir, ec);
    return res;
}

} // namespace hb::toolbox
