#pragma once

#include <SDL3/SDL_dialog.h>

namespace hb::ui {

// Same as SDL_ShowSaveFileDialog, but asks before an existing file is replaced and adds the file ending of
// the first filter if none was typed. SDL 3.2 does neither on Windows. The callback runs on another thread.
void show_save_dialog(SDL_DialogFileCallback callback, void* userdata, SDL_Window* window,
                      const SDL_DialogFileFilter* filters, int filter_count, const char* default_name);

} // namespace hb::ui
