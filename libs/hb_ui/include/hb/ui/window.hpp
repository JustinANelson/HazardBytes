#pragma once

struct SDL_Window;

namespace hb {
class Prefs;
}

namespace hb::ui {

// Fits a newly created window on its screen, title bar included, and maximizes it if it was closed that way.
// Call after setting the minimum size.
void restore_window(SDL_Window* window, const Prefs& prefs);

// Remembers the window for next time (win_w, win_h, win_max). A maximized or minimized window keeps the
// last normal size, because a normal window as large as a maximized one doesn't fit on the screen.
void save_window(SDL_Window* window, Prefs& prefs);

} // namespace hb::ui
