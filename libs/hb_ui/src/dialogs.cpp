#include "hb/ui/dialogs.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <commdlg.h>
#endif

namespace hb::ui {

#ifdef _WIN32
namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(std::max(0, n)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(const wchar_t* s) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    out.resize(static_cast<std::size_t>(n) - 1);
    return out;
}

} // namespace

void show_save_dialog(SDL_DialogFileCallback callback, void* userdata, SDL_Window* window,
                      const SDL_DialogFileFilter* filters, int filter_count, const char* default_name) {
    std::wstring filter_text; // name, NUL, "*.a;*.b", NUL, ..., NUL
    std::wstring ending;
    for (int i = 0; i < filter_count; ++i) {
        const std::string pattern = filters[i].pattern;
        std::string masks;
        for (std::size_t from = 0; from <= pattern.size();) {
            const std::size_t to = std::min(pattern.find(';', from), pattern.size());
            const std::string one = pattern.substr(from, to - from);
            if (!masks.empty()) masks += ';';
            masks += one == "*" ? "*.*" : "*." + one;
            if (ending.empty() && one != "*") ending = widen(one);
            from = to + 1;
        }
        filter_text += widen(filters[i].name) + L'\0' + widen(masks) + L'\0';
    }
    filter_text += L'\0';
    std::wstring name = widen(default_name != nullptr ? default_name : "");
    std::replace(name.begin(), name.end(), L'/', L'\\');
    auto* owner = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                                           SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));

    std::thread([=] {
        std::vector<wchar_t> file(32768, L'\0');
        std::copy_n(name.begin(), std::min(name.size(), file.size() - 1), file.begin());
        OPENFILENAMEW d{};
        d.lStructSize = sizeof(d);
        d.hwndOwner = owner;
        d.lpstrFilter = filter_count > 0 ? filter_text.c_str() : nullptr;
        d.nFilterIndex = 1;
        d.lpstrFile = file.data();
        d.nMaxFile = static_cast<DWORD>(file.size());
        d.lpstrDefExt = ending.empty() ? nullptr : ending.c_str();
        d.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
        if (GetSaveFileNameW(&d)) {
            const std::string chosen = narrow(file.data());
            const char* const list[] = {chosen.c_str(), nullptr};
            callback(userdata, list, static_cast<int>(d.nFilterIndex) - 1);
        } else if (CommDlgExtendedError() == 0) { // cancelled
            const char* const none[] = {nullptr};
            callback(userdata, none, -1);
        } else {
            SDL_SetError("The save window could not be opened");
            callback(userdata, nullptr, -1);
        }
    }).detach();
}

#else

void show_save_dialog(SDL_DialogFileCallback callback, void* userdata, SDL_Window* window,
                      const SDL_DialogFileFilter* filters, int filter_count, const char* default_name) {
    SDL_ShowSaveFileDialog(callback, userdata, window, filters, filter_count, default_name);
}

#endif

} // namespace hb::ui
