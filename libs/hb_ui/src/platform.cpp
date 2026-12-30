#include "hb/ui/platform.hpp"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shellapi.h>
#endif

#include <cstdint>
#include <string>
#include <vector>

namespace hb::ui {

#ifdef _WIN32
namespace {

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::wstring current_exe_path_w() {
    std::vector<wchar_t> buf(MAX_PATH);
    while (true) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size()) {
            return std::wstring(buf.data(), len);
        }
        buf.resize(buf.size() * 2);
    }
}

} // namespace
#endif

bool reveal_in_file_manager(const std::filesystem::path& path) {
#ifdef _WIN32
    std::wstring args = L"/select,\"" + path.wstring() + L"\"";
    HINSTANCE res = ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<std::intptr_t>(res) > 32;
#else
    (void)path;
    return false;
#endif
}

bool open_path(const std::filesystem::path& path) {
#ifdef _WIN32
    std::wstring target = path.wstring();
    HINSTANCE res = ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<std::intptr_t>(res) > 32;
#else
    (void)path;
    return false;
#endif
}

bool is_running_elevated() {
#ifdef _WIN32
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD ret_len = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &ret_len);
    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
#else
    return false;
#endif
}

bool relaunch_elevated(const std::string& args) {
#ifdef _WIN32
    const std::wstring exe = current_exe_path_w();
    if (exe.empty()) {
        return false;
    }
    const std::wstring wargs = utf8_to_wide(args);
    HINSTANCE res = ShellExecuteW(
        nullptr,
        L"runas",
        exe.c_str(),
        wargs.empty() ? nullptr : wargs.c_str(),
        nullptr,
        SW_SHOWNORMAL);
    return reinterpret_cast<std::intptr_t>(res) > 32;
#else
    (void)args;
    return false;
#endif
}

bool move_to_recycle_bin(const std::filesystem::path& path, std::string* error_out) {
#ifdef _WIN32
    std::wstring target = path.wstring();
    if (target.empty()) {
        if (error_out != nullptr) *error_out = "Empty path.";
        return false;
    }
    // SHFileOperationW requires a double-null-terminated string.
    target.push_back(L'\0');
    target.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = target.c_str();
    // Network drives, USB sticks and very large items have no Recycle Bin. Windows would delete those
    // for good without a word, so FOF_WANTNUKEWARNING makes it ask first.
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT | FOF_WANTNUKEWARNING;

    const int rc = SHFileOperationW(&op);
    if (rc != 0 || op.fAnyOperationsAborted) {
        if (error_out != nullptr) {
            *error_out = op.fAnyOperationsAborted
                             ? "Operation aborted."
                             : ("Shell recycle bin error code: " + std::to_string(rc));
        }
        return false;
    }
    return true;
#else
    (void)path;
    if (error_out != nullptr) *error_out = "Recycle bin not implemented on this platform.";
    return false;
#endif
}

} // namespace hb::ui
