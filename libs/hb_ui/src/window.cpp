#include "hb/ui/window.hpp"

#include "hb/prefs.hpp"

#include <SDL3/SDL.h>

#include <algorithm>

namespace hb::ui {

void restore_window(SDL_Window* window, const Prefs& prefs) {
    if (window == nullptr) return;
    SDL_Rect screen{}; // without the taskbar
    int w = 0, h = 0;
    if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window), &screen) && SDL_GetWindowSize(window, &w, &h)) {
        int top = 0, left = 0, bottom = 0, right = 0;
        if (!SDL_GetWindowBordersSize(window, &top, &left, &bottom, &right)) top = 32;
        const int room_w = screen.w - left - right, room_h = screen.h - top - bottom;
        const int fit_w = std::min(w, room_w), fit_h = std::min(h, room_h);
        if (fit_w != w || fit_h != h) {
            SDL_SetWindowSize(window, fit_w, fit_h);
            SDL_SyncWindow(window);
            SDL_GetWindowSize(window, &w, &h); // the minimum size may be larger than the screen
        }
        // If it can't fit, the title bar is the part that must stay in reach.
        SDL_SetWindowPosition(window, screen.x + left + std::max(0, (room_w - w) / 2),
                              screen.y + top + std::max(0, (room_h - h) / 2));
    }
    if (prefs.get_bool("win_max", false)) SDL_MaximizeWindow(window);
}

void save_window(SDL_Window* window, Prefs& prefs) {
    if (window == nullptr) return;
    const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    if ((flags & SDL_WINDOW_MINIMIZED) != 0) return;
    const bool maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
    prefs.set_bool("win_max", maximized);
    int w = 0, h = 0;
    if (maximized || !SDL_GetWindowSize(window, &w, &h)) return;
    prefs.set_int("win_w", w);
    prefs.set_int("win_h", h);
}

} // namespace hb::ui
