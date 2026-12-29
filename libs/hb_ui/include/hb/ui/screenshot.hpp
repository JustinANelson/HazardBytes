#pragma once

#include <filesystem>

struct SDL_Renderer;

namespace hb::ui {

bool save_renderer_png(SDL_Renderer* renderer, const std::filesystem::path& path);

} // namespace hb::ui
