#include "hb/ui/screenshot.hpp"
#include "hb/image_io.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace hb::ui {

bool save_renderer_png(SDL_Renderer* renderer, const std::filesystem::path& path) {
    if (renderer == nullptr) {
        return false;
    }
    SDL_Surface* raw = SDL_RenderReadPixels(renderer, nullptr);
    if (raw == nullptr) {
        return false;
    }
    SDL_Surface* rgba = SDL_ConvertSurface(raw, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(raw);
    if (rgba == nullptr) {
        return false;
    }

    const int w = rgba->w;
    const int h = rgba->h;
    bool ok = false;
    if (rgba->pitch == w * 4) {
        ok = hb::write_rgba_png(path, w, h, static_cast<const std::uint8_t*>(rgba->pixels));
    } else {
        std::vector<std::uint8_t> packed(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
        const auto* src = static_cast<const std::uint8_t*>(rgba->pixels);
        for (int y = 0; y < h; ++y) {
            std::copy_n(src + static_cast<std::size_t>(y) * static_cast<std::size_t>(rgba->pitch),
                        static_cast<std::size_t>(w) * 4u,
                        packed.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u);
        }
        ok = hb::write_rgba_png(path, w, h, packed.data());
    }
    SDL_DestroySurface(rgba);
    return ok;
}

} // namespace hb::ui
