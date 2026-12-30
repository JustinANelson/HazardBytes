#include "hb/view/viewer.hpp"
#include "hb/files.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
#include "hb/ui/platform.hpp"
#include "hb/ui/screenshot.hpp"
#include "hb/ui/theme.hpp"
#include "hb/ui/window.hpp"
#include "hb/version.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::filesystem::path fs_path_from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

struct PendingOpenPick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_open_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* p = static_cast<PendingOpenPick*>(userdata);
    if (!p || !filelist || !filelist[0] || !filelist[0][0]) return;
    {
        std::lock_guard<std::mutex> lock(p->mutex);
        p->path = filelist[0];
        p->has_value = true;
    }
    SDL_Event ev{};
    ev.type = p->wake_event;
    SDL_PushEvent(&ev);
}

SDL_Texture* upload_texture(SDL_Renderer* renderer, const hb::view::DecodedImage& img) {
    if (img.empty()) return nullptr;
    const auto side = SDL_GetNumberProperty(SDL_GetRendererProperties(renderer), SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 0);
    const auto small = hb::view::shrink_to_side(img, side > 0 ? static_cast<int>(side) : 16384);
    const auto& shown = small.empty() ? img : small;
    SDL_Texture* tx = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888,
                                        SDL_TEXTUREACCESS_STATIC, shown.info.width, shown.info.height);
    if (tx) SDL_UpdateTexture(tx, nullptr, shown.rgba.data(), shown.info.width * 4);
    return tx;
}

hb::view::DecodedImage make_demo_image() {
    hb::view::DecodedImage img;
    img.info.path = "site_ahu01_overview.jpg";
    img.info.width = 960;
    img.info.height = 600;
    img.info.file_bytes = 2841200;
    img.info.exif_orientation = 6;
    img.info.format_name = "JPEG";
    img.rgba.assign(static_cast<std::size_t>(img.info.width) * img.info.height * 4u, 255);
    for (int y = 0; y < img.info.height; ++y) {
        for (int x = 0; x < img.info.width; ++x) {
            auto* p = img.rgba.data() + (static_cast<std::size_t>(y) * img.info.width + x) * 4u;
            const bool grid = (x % 48 == 0 || y % 48 == 0);
            const std::uint8_t base_r = static_cast<std::uint8_t>(26 + (x * 28) / img.info.width);
            const std::uint8_t base_g = static_cast<std::uint8_t>(30 + (y * 26) / img.info.height);
            const std::uint8_t base_b = static_cast<std::uint8_t>(38 + (y * 18) / img.info.height);
            p[0] = grid ? 62 : base_r;
            p[1] = grid ? 60 : base_g;
            p[2] = grid ? 56 : base_b;
            p[3] = 255;
        }
    }
    // Draw a crisp amber technical frame & crosshair target
    auto box = [&](int x0, int y0, int x1, int y1, int t, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                if (x < x0 + t || x >= x1 - t || y < y0 + t || y >= y1 - t) {
                    auto* p = img.rgba.data() + (static_cast<std::size_t>(y) * img.info.width + x) * 4u;
                    p[0] = r; p[1] = g; p[2] = b; p[3] = 255;
                }
            }
        }
    };
    box(120, 90, 840, 510, 4, 245, 166, 35);
    box(180, 150, 460, 450, 3, 224, 222, 214);
    box(500, 150, 780, 300, 3, 96, 175, 240);
    box(500, 324, 780, 450, 3, 86, 204, 134);
    return img;
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string_view(argv[i]) == "--version") {
            std::printf("%s\n", hb::kVersion);
            return 0;
        }
    }

    const bool portable = hb::is_portable_mode(argc, argv);
    const auto prefs_path = hb::resolve_config_dir("View", portable) / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    bool dark = prefs.get_bool("dark_theme", true);
    bool show_info = prefs.get_bool("show_info", false);
    const int init_w = std::clamp(prefs.get_int("win_w", 1120), 860, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 720), 560, 1600);

    std::string screenshot_path;
    std::string open_arg;
    bool demo_verify = false;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") demo_verify = true;
        else if (a == "--light") dark = false;
        else if (a == "--open" && i + 1 < argc) open_arg = argv[++i];
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
        else if (a.rfind("--", 0) != 0 && open_arg.empty()) open_arg = argv[i];
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    PendingOpenPick open_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes View v") + hb::kVersion + (portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), init_w, init_h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 860, 560);
    if (screenshot_path.empty()) hb::ui::restore_window(window, prefs);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software") : nullptr;
    if (!renderer && window) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) { SDL_Quit(); return 1; }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;
    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(dark, hb::ui::kAccentView);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    std::vector<std::filesystem::path> siblings;
    std::mutex sib_mutex;
    std::atomic<bool> sib_loading{false};
    bool sib_ready = false;
    std::vector<std::filesystem::path> pending_sibs;
    std::thread sib_worker;

    int cur_idx = -1;
    hb::view::DecodedImage cur_img;
    SDL_Texture* cur_tex = nullptr;
    hb::view::DecodedImage cmp_img;
    SDL_Texture* cmp_tex = nullptr;
    bool compare_mode = false;
    hb::view::ImagePrefetcher prefetcher;

    float zoom = 1.0f;
    ImVec2 pan(0, 0);
    bool fit_pending = true;
    bool open_shortcuts = false;
    bool open_recycle_modal = false;
    std::string toast = "Open or drop an image - Left/Right browse (async prefetch), Wheel zoom, Compare side-by-side.";

    auto set_current_tex = [&]() {
        if (cur_tex) { SDL_DestroyTexture(cur_tex); cur_tex = nullptr; }
        cur_tex = upload_texture(renderer, cur_img);
        fit_pending = true;
    };

    auto start_sibling_scan = [&](const std::filesystem::path& p) {
        if (sib_worker.joinable()) sib_worker.join();
        sib_loading.store(true, std::memory_order_release);
        sib_worker = std::thread([&sib_mutex, &sib_loading, &sib_ready, &pending_sibs, p]() {
            auto list = hb::view::list_sibling_images(p);
            {
                std::lock_guard<std::mutex> lock(sib_mutex);
                pending_sibs = std::move(list);
                sib_ready = true;
            }
            sib_loading.store(false, std::memory_order_release);
        });
    };

    auto load_path = [&](const std::filesystem::path& given, bool rescan_dir) {
        std::error_code abs_ec;
        const auto full = std::filesystem::absolute(given, abs_ec); // its folder is needed for Prev and Next
        const auto p = abs_ec ? given : full;
        hb::view::DecodedImage loaded;
        if (!prefetcher.take_if_ready(p, loaded)) {
            loaded = hb::view::load_image_rgba(p, true);
        }
        if (loaded.empty()) {
            toast = "Failed to load: " + hb::path_utf8(p.filename());
            return false;
        }
        cur_img = std::move(loaded);
        set_current_tex();
        if (rescan_dir) {
            start_sibling_scan(p);
        } else if (cur_idx >= 0 && cur_idx + 1 < static_cast<int>(siblings.size())) {
            prefetcher.request(siblings[static_cast<std::size_t>(cur_idx + 1)]);
        }
        toast = hb::path_utf8(p.filename());
        if (!cur_tex) toast += ": not enough graphics memory to show it.";
        else if (float tw = 0, th = 0; SDL_GetTextureSize(cur_tex, &tw, &th) && static_cast<int>(tw) < cur_img.info.width) {
            toast += " - larger than the graphics card can show, so fine detail is reduced.";
        }
        return true;
    };

    auto step_image = [&](int delta) {
        if (siblings.empty() || cur_idx < 0) return;
        const int n = static_cast<int>(siblings.size());
        // Pictures that cannot be read are passed over, so the one on screen is always the current one.
        std::string unreadable;
        for (int step = 0; step < n; ++step) {
            cur_idx = (cur_idx + delta + n) % n;
            if (load_path(siblings[static_cast<std::size_t>(cur_idx)], false)) break;
            unreadable = toast;
        }
        if (!unreadable.empty()) toast = unreadable + " (passed over)";
    };

    if (!open_arg.empty()) {
        load_path(fs_path_from_utf8(open_arg), true);
    } else if (demo_verify) {
        cur_img = make_demo_image();
        set_current_tex();
        show_info = true;
        toast = "Instant native viewer with EXIF auto-orient, async prefetch & side-by-side Compare.";
    }

    static constexpr hb::ui::ShortcutEntry kShortcuts[] = {
        {"Left / Right", "Previous / Next image in folder"},
        {"Mouse Wheel", "Zoom in / out"},
        {"F", "Fit to window"},
        {"1", "Actual size (100%)"},
        {"I", "Toggle Metadata Info panel"},
        {"F1", "Show keyboard shortcuts"},
    };

    bool running = true, needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 6, frame_counter = 0;

    while (running) {
        const bool busy = sib_loading.load(std::memory_order_acquire);
        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : ((busy || idle_frames > 0)
                                       ? SDL_WaitEventTimeout(&ev, 16)
                                       : SDL_WaitEvent(&ev));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window))) {
                    running = false;
                } else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                } else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data) {
                    load_path(fs_path_from_utf8(ev.drop.data), true);
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        {
            std::lock_guard<std::mutex> lock(open_pick.mutex);
            if (open_pick.has_value) {
                const auto p = fs_path_from_utf8(open_pick.path);
                open_pick.has_value = false;
                load_path(p, true);
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(sib_mutex);
            if (sib_ready) {
                siblings = std::move(pending_sibs);
                sib_ready = false;
                cur_idx = -1;
                for (int i = 0; i < static_cast<int>(siblings.size()); ++i) {
                    if (siblings[static_cast<std::size_t>(i)] == cur_img.info.path) {
                        cur_idx = i;
                        break;
                    }
                }
                if (cur_idx >= 0 && cur_idx + 1 < static_cast<int>(siblings.size())) {
                    prefetcher.request(siblings[static_cast<std::size_t>(cur_idx + 1)]);
                }
                needs_redraw = true;
            }
        }

        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        if (!io.WantTextInput) {
            if (ImGui::IsKeyPressed(ImGuiKey_F1)) open_shortcuts = true;
            if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) step_image(-1);
            if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) step_image(+1);
            if (ImGui::IsKeyPressed(ImGuiKey_F)) fit_pending = true;
            if (ImGui::IsKeyPressed(ImGuiKey_1)) { zoom = 1.0f; pan = ImVec2(0, 0); }
            if (ImGui::IsKeyPressed(ImGuiKey_I)) show_info = !show_info;
        }

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("ViewRoot", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Fast Native Image Viewer & Comparator";
            hb::ui::draw_brand_header("View", sub.c_str(), hb::ui::kAccentView, portable, dark);
        }

        if (ImGui::Button("Open...")) {
            static constexpr SDL_DialogFileFilter kImg[] = {{"Images", "jpg;jpeg;png;bmp;gif;tga;psd;hdr"}, {"All files", "*"}};
            SDL_ShowOpenFileDialog(on_open_picked, &open_pick, window, kImg, 2, nullptr, false);
        }
        hb::ui::same_line_wrap(60.0f, 4.0f);
        ImGui::BeginDisabled(siblings.size() < 2);
        if (ImGui::Button("< Prev")) step_image(-1);
        ImGui::SameLine(0.0f, 3.0f);
        if (ImGui::Button("Next >")) step_image(+1);
        ImGui::EndDisabled();
        hb::ui::same_line_wrap(44.0f, 6.0f);
        if (ImGui::Button("Fit")) fit_pending = true;
        ImGui::SameLine(0.0f, 3.0f);
        if (ImGui::Button("100%")) { zoom = 1.0f; pan = ImVec2(0, 0); }

        ImGui::BeginDisabled(cur_img.empty());
        hb::ui::same_line_wrap(64.0f, 6.0f);
        if (ImGui::Button("Rot CW")) { hb::view::rotate_image_90(cur_img, true); set_current_tex(); }
        hb::ui::same_line_wrap(56.0f, 3.0f);
        if (ImGui::Button("Flip H")) { hb::view::flip_image(cur_img, true); set_current_tex(); }
        hb::ui::same_line_wrap(76.0f, 6.0f);
        if (compare_mode) {
            ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
        }
        if (ImGui::Button(compare_mode ? "Unpin" : "Compare")) {
            if (!compare_mode) {
                cmp_img = cur_img;
                if (cmp_tex) SDL_DestroyTexture(cmp_tex);
                cmp_tex = upload_texture(renderer, cmp_img);
                compare_mode = (cmp_tex != nullptr);
                toast = "Pinned " + hb::path_utf8(cmp_img.info.path.filename()) + " for side-by-side compare.";
            } else {
                compare_mode = false;
                if (cmp_tex) { SDL_DestroyTexture(cmp_tex); cmp_tex = nullptr; }
                cmp_img = {};
            }
        }
        if (compare_mode) ImGui::PopStyleColor(2);
        hb::ui::same_line_wrap(50.0f, 4.0f);
        if (show_info) {
            ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
        }
        if (ImGui::Button("Info")) show_info = !show_info;
        if (show_info) ImGui::PopStyleColor(2);
        hb::ui::same_line_wrap(50.0f, 6.0f);
        if (ImGui::Button("Copy")) {
            toast = hb::view::copy_image_to_clipboard(cur_img) ? "Copied image to clipboard." : "Copy failed.";
        }
        hb::ui::same_line_wrap(66.0f, 4.0f);
        if (ImGui::Button("Convert")) {
            const auto conv = hb::get_executable_dir().parent_path() / "convert" / "hb_convert.exe";
            const auto conv_sib = hb::get_executable_dir() / "hb_convert.exe";
            const auto target = std::filesystem::exists(conv_sib) ? conv_sib : conv;
            if (std::filesystem::exists(target)) {
                hb::ui::open_path(target);
                toast = "Opened HazardBytes Convert.";
            } else {
                toast = "hb_convert.exe not found next to hb_view.exe.";
            }
        }
        hb::ui::same_line_wrap(60.0f, 4.0f);
        if (ImGui::Button("Reveal") && std::filesystem::exists(cur_img.info.path)) {
            hb::ui::reveal_in_file_manager(cur_img.info.path);
        }
        hb::ui::same_line_wrap(66.0f, 4.0f);
        if (ImGui::Button("Recycle") && std::filesystem::exists(cur_img.info.path)) {
            open_recycle_modal = true;
        }
        ImGui::EndDisabled();

        const float body_h = std::max(120.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 6.0f);
        const float info_w = show_info ? 260.0f : 0.0f;
        const float view_w = std::max(200.0f, ImGui::GetContentRegionAvail().x - (show_info ? (info_w + 8.0f) : 0.0f));

        ImGui::BeginChild("ViewCanvas", ImVec2(view_w, body_h), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        if (!cur_img.empty() && !cur_tex) {
            ImGui::TextDisabled("There is not enough graphics memory to show this picture.");
        } else if (cur_img.empty()) {
            ImGui::TextDisabled("Click 'Open...' or drag & drop any JPG / PNG / BMP / GIF / TGA / PSD / HDR image here.");
        } else {
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            if (fit_pending) {
                const float pane_w = compare_mode ? (avail.x * 0.5f - 6.0f) : avail.x;
                zoom = std::min(1.0f, std::min((pane_w - 16.0f) / cur_img.info.width,
                                               (avail.y - 16.0f) / cur_img.info.height));
                zoom = std::max(0.05f, zoom);
                pan = ImVec2(0, 0);
                fit_pending = false;
            }
            const ImVec2 area_pos = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton("##view_area", avail);
            const bool hovered = ImGui::IsItemHovered();
            if (hovered && std::fabs(io.MouseWheel) > 0.01f) {
                zoom = std::clamp(zoom * (io.MouseWheel > 0 ? 1.15f : 0.87f), 0.05f, 16.0f);
            }
            if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
                pan.x += io.MouseDelta.x;
                pan.y += io.MouseDelta.y;
            }

            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (compare_mode && cmp_tex) {
                const float hw = avail.x * 0.5f - 4.0f;
                const float cw = cmp_img.info.width * zoom, ch = cmp_img.info.height * zoom;
                const ImVec2 cp(area_pos.x + (hw - cw) * 0.5f + pan.x, area_pos.y + (avail.y - ch) * 0.5f + pan.y);
                dl->PushClipRect(area_pos, ImVec2(area_pos.x + hw, area_pos.y + avail.y), true);
                dl->AddImage(reinterpret_cast<ImTextureID>(cmp_tex), cp, ImVec2(cp.x + cw, cp.y + ch));
                dl->PopClipRect();

                const float dw = cur_img.info.width * zoom, dh = cur_img.info.height * zoom;
                const ImVec2 dp(area_pos.x + hw + 8.0f + (hw - dw) * 0.5f + pan.x,
                                area_pos.y + (avail.y - dh) * 0.5f + pan.y);
                dl->PushClipRect(ImVec2(area_pos.x + hw + 8.0f, area_pos.y), ImVec2(area_pos.x + avail.x, area_pos.y + avail.y), true);
                dl->AddImage(reinterpret_cast<ImTextureID>(cur_tex), dp, ImVec2(dp.x + dw, dp.y + dh));
                dl->PopClipRect();
                dl->AddRectFilled(ImVec2(area_pos.x + hw + 3.0f, area_pos.y),
                                  ImVec2(area_pos.x + hw + 5.0f, area_pos.y + avail.y),
                                  IM_COL32(245, 166, 35, 220));
            } else {
                const float dw = cur_img.info.width * zoom, dh = cur_img.info.height * zoom;
                const ImVec2 dp(area_pos.x + (avail.x - dw) * 0.5f + pan.x,
                                area_pos.y + (avail.y - dh) * 0.5f + pan.y);
                dl->AddImage(reinterpret_cast<ImTextureID>(cur_tex), dp, ImVec2(dp.x + dw, dp.y + dh));
            }
        }
        ImGui::EndChild();

        if (show_info) {
            ImGui::SameLine();
            ImGui::BeginChild("ViewInfo", ImVec2(0, body_h), true);
            ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "Image Info");
            ImGui::Separator();
            if (!cur_img.empty()) {
                ImGui::TextDisabled("File");
                ImGui::TextWrapped("%s", hb::path_utf8(cur_img.info.path.filename()).c_str());
                ImGui::Spacing();
                ImGui::TextDisabled("Format");
                ImGui::TextUnformatted(cur_img.info.format_name.c_str());
                ImGui::Spacing();
                ImGui::TextDisabled("Dimensions");
                ImGui::Text("%d x %d px", cur_img.info.width, cur_img.info.height);
                ImGui::Spacing();
                ImGui::TextDisabled("File Size");
                ImGui::TextUnformatted(hb::format_bytes(cur_img.info.file_bytes).c_str());
                ImGui::Spacing();
                ImGui::TextDisabled("EXIF Orientation");
                ImGui::Text("%d%s", cur_img.info.exif_orientation,
                            cur_img.info.exif_orientation > 1 ? " (auto-applied)" : " (normal)");
                ImGui::Spacing();
                ImGui::TextDisabled("Zoom");
                ImGui::Text("%d%%", static_cast<int>(zoom * 100.0f));
                if (cur_idx >= 0 && !siblings.empty()) {
                    ImGui::Spacing();
                    ImGui::TextDisabled("Folder Position");
                    ImGui::Text("%d / %zu", cur_idx + 1, siblings.size());
                }
            } else {
                ImGui::TextDisabled("No image loaded.");
            }
            ImGui::EndChild();
        }

        if (open_recycle_modal) {
            ImGui::OpenPopup("ConfirmRecycleImg");
            open_recycle_modal = false;
        }
        if (ImGui::BeginPopupModal("ConfirmRecycleImg", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Move %s to the Recycle Bin?", hb::path_utf8(cur_img.info.path.filename()).c_str());
            if (ImGui::Button("Recycle", ImVec2(100, 0))) {
                std::string err;
                const auto gone = cur_img.info.path;
                if (hb::ui::move_to_recycle_bin(gone, &err)) {
                    std::erase(siblings, gone);
                    cur_img = {};
                    if (cur_tex) { SDL_DestroyTexture(cur_tex); cur_tex = nullptr; }
                    if (siblings.empty() || cur_idx < 0) {
                        cur_idx = -1;
                    } else { // on to the picture that followed it
                        const int n = static_cast<int>(siblings.size());
                        cur_idx = (cur_idx - 1 + n) % n;
                        step_image(+1);
                    }
                    toast = "Recycled image.";
                } else {
                    toast = "Recycle failed: " + err;
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        ImGui::Separator();
        ImGui::TextDisabled("%d/%zu  |  %d%%  |  ",
                            (cur_idx >= 0 ? cur_idx + 1 : 0), siblings.size(), static_cast<int>(zoom * 100.0f));
        ImGui::SameLine();
        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "%s", toast.c_str());

        hb::ui::draw_shortcuts_modal(open_shortcuts, "View", kShortcuts, std::size(kShortcuts));
        ImGui::End();

        ImGui::Render();
        unsigned char cr = 17, cg = 18, cb = 21;
        hb::ui::get_clear_rgb(dark, cr, cg, cb);
        SDL_SetRenderDrawColor(renderer, cr, cg, cb, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
        if (!screenshot_path.empty() && ++frame_counter >= 5) {
            hb::ui::save_renderer_png(renderer, screenshot_path);
            running = false;
        }
        if (screenshot_path.empty()) SDL_RenderPresent(renderer);
    }

    prefetcher.cancel();
    if (sib_worker.joinable()) sib_worker.join();
    if (cur_tex) SDL_DestroyTexture(cur_tex);
    if (cmp_tex) SDL_DestroyTexture(cmp_tex);
    if (screenshot_path.empty()) {
        prefs.set_bool("dark_theme", dark);
        prefs.set_bool("show_info", show_info);
        hb::ui::save_window(window, prefs);
        prefs.save(prefs_path);
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
