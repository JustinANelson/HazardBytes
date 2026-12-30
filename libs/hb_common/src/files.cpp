#include "hb/files.hpp"

#include <cstdlib>
#include <cstring>
#include <fstream>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace hb {

std::string path_utf8(const std::filesystem::path& p) {
#ifdef _WIN32
    const std::wstring& w = p.native();
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
#else
    return p.native();
#endif
}

std::filesystem::path env_path(const char* name) {
#ifdef _WIN32
    const std::wstring wide(name, name + std::strlen(name));
    std::wstring value(32768, L'\0'); // the longest Windows allows
    const DWORD n = GetEnvironmentVariableW(wide.c_str(), value.data(), static_cast<DWORD>(value.size()));
    if (n == 0 || n >= value.size()) return {};
    value.resize(n);
    return value;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::filesystem::path(value) : std::filesystem::path();
#endif
}

bool write_file_atomic(const std::filesystem::path& path, std::string_view bytes, std::string* error_out) {
    std::filesystem::path part = path;
    part += ".hb-part"; // not ".part": browsers use that for downloads
    std::error_code ec;
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.flush();
        out.close();
        if (!out) {
            std::filesystem::remove(part, ec);
            if (error_out != nullptr) *error_out = "Unable to write output file.";
            return false;
        }
    }
#ifdef _WIN32
    // On the disk before it takes the old file's place, or a power cut could leave an empty file.
    if (HANDLE h = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr); h != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(h);
        CloseHandle(h);
    }
#endif
    std::filesystem::rename(part, path, ec);
    if (!ec) return true;
    const std::string reason = ec.message();
    std::filesystem::remove(part, ec);
    if (error_out != nullptr) *error_out = "Unable to replace output file (is it open in another program?): " + reason;
    return false;
}

} // namespace hb
