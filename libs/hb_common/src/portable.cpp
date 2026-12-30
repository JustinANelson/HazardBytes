#include "hb/portable.hpp"

#include "hb/files.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <unistd.h>
#endif

namespace hb {

std::filesystem::path get_executable_path() {
#ifdef _WIN32
    std::vector<wchar_t> buffer(MAX_PATH);
    while (true) {
        DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len == 0) {
            return {};
        }
        if (len < buffer.size()) {
            return std::filesystem::path(std::wstring(buffer.data(), len));
        }
        buffer.resize(buffer.size() * 2);
    }
#else
    std::array<char, 4096> buffer{};
    ssize_t len = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
    if (len > 0) {
        return std::filesystem::path(std::string(buffer.data(), static_cast<std::size_t>(len)));
    }
    return {};
#endif
}

std::filesystem::path get_executable_dir() {
    const auto exe = get_executable_path();
    return exe.empty() ? std::filesystem::current_path() : exe.parent_path();
}

bool is_portable_mode(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr && std::string_view(argv[i]) == "--portable") {
            return true;
        }
    }

    const auto exe_dir = get_executable_dir();
    std::error_code ec;
    for (const char* marker : {".portable", "portable.txt", "portable.flag"}) {
        if (std::filesystem::exists(exe_dir / marker, ec) && !ec) {
            return true;
        }
        ec.clear();
    }
    return false;
}

std::filesystem::path resolve_config_dir(std::string_view app_name, bool portable) {
    if (portable) {
        return get_executable_dir() / "config";
    }

#ifdef _WIN32
    if (const auto appdata = env_path("APPDATA"); !appdata.empty()) {
        return appdata / "HazardBytes" / std::filesystem::path(app_name);
    }
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg != '\0') {
        return std::filesystem::path(xdg) / "HazardBytes" / std::filesystem::path(app_name);
    }
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        return std::filesystem::path(home) / ".config" / "HazardBytes" / std::filesystem::path(app_name);
    }
#endif

    return get_executable_dir() / "config";
}

std::string format_bytes(std::uint64_t bytes) {
    constexpr std::array<std::string_view, 5> kUnits = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    std::size_t unit_index = 0;

    while (value >= 1024.0 && unit_index + 1 < kUnits.size()) {
        value /= 1024.0;
        ++unit_index;
    }

    std::ostringstream oss;
    if (unit_index == 0) {
        oss << bytes << ' ' << kUnits[unit_index];
    } else {
        oss << std::fixed << std::setprecision(value >= 100.0 ? 0 : 1) << value << ' ' << kUnits[unit_index];
    }
    return oss.str();
}

} // namespace hb
