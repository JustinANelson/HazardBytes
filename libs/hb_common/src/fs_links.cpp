#include "hb/fs_links.hpp"

#include <system_error>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace hb {

bool is_link(const std::filesystem::path& p) {
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        return false;
    }
    WIN32_FIND_DATAW data{};
    const HANDLE find = FindFirstFileW(p.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        return true;
    }
    FindClose(find);
    return IsReparseTagNameSurrogate(data.dwReserved0) != 0;
#else
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    return ec || std::filesystem::is_symlink(st);
#endif
}

} // namespace hb
