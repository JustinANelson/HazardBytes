#include "hb/convert/converter.hpp"
#include "hb/portable.hpp"
#include "hb/ui/platform.hpp"
#include "hb/ui/screenshot.hpp"
#include "hb/ui/theme.hpp"
#include "hb/version.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::filesystem::path fs_path_from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

struct PendingPick {
    std::mutex mutex;
    std::vector<std::string> paths;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* p = static_cast<PendingPick*>(userdata);
    if (!p || !filelist) return;
    {
        std::lock_guard<std::mutex> lock(p->mutex);
        p->paths.clear();
        for (int i = 0; filelist[i] != nullptr && filelist[i][0] != '\0'; ++i) {
            p->paths.emplace_back(filelist[i]);
        }
        p->has_value = !p->paths.empty();
    }
    SDL_Event ev{};
    ev.type = p->wake_event;
    SDL_PushEvent(&ev);
}

} // namespace

int main(int argc, char** argv) {
    const bool portable = hb::is_portable_mode(argc, argv);
    std::string screenshot_path;
    bool demo_verify = false;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") demo_verify = true;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    PendingPick files_pick{.wake_event = wake_evt};
    PendingPick out_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Convert v") + hb::kVersion + (portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), 1020, 640, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 820, 540);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software") : nullptr;
    if (!renderer && window) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) { SDL_Quit(); return 1; }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    bool dark = true;
    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(dark, hb::ui::kAccentConvert);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    std::vector<std::filesystem::path> queue;
    std::vector<hb::convert::ConvertItemResult> results;
    std::filesystem::path out_dir;
    hb::convert::ConvertOptions opts{};
    int max_dim_idx = 2; // 1920
    int target_sz_idx = 0; // Off
    static constexpr int kMaxDims[] = {0, 2560, 1920, 1280, 800};
    static constexpr const char* kMaxDimLabels[] = {"Original", "2560 px", "1920 px", "1280 px", "800 px"};
    static constexpr std::uint64_t kTargetSizes[] = {0, 500ULL * 1024ULL, 1024ULL * 1024ULL, 2ULL * 1024ULL * 1024ULL, 5ULL * 1024ULL * 1024ULL};
    static constexpr const char* kTargetLabels[] = {"Off", "<= 500 KB", "<= 1 MB", "<= 2 MB", "<= 5 MB"};
    static constexpr const char* kFmtLabels[] = {"JPG (EXIF stripped)", "PNG (EXIF stripped)", "BMP"};
    std::string toast = "Drop JPG / PNG / BMP files here - EXIF orientation is auto-applied upright before GPS/EXIF is stripped.";

    if (demo_verify) {
        results.push_back({fs_path_from_utf8("site_photo_001.jpg"), fs_path_from_utf8("site_photo_001_hb.jpg"), 3024, 4032, 1440, 1920, 4820000, 412000, 6, 82, true, ""});
        results.push_back({fs_path_from_utf8("footing_rebar_02.png"), fs_path_from_utf8("footing_rebar_02_hb.jpg"), 3840, 2160, 1920, 1080, 6190000, 368000, 1, 85, true, ""});
        results.push_back({fs_path_from_utf8("panel_label_03.jpg"), fs_path_from_utf8("panel_label_03_hb.jpg"), 2560, 1920, 1920, 1440, 2140000, 285000, 1, 85, true, ""});
        target_sz_idx = 1; // <= 500 KB
        toast = "Converted 3 images - EXIF orientation fixed & GPS/EXIF stripped (saved 12.1 MB).";
    }

    bool running = true, needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 6, frame_counter = 0;

    while (running) {
        SDL_Event ev;
        if (screenshot_path.empty() ? SDL_WaitEventTimeout(&ev, idle_frames > 0 ? 16 : 250) : SDL_PollEvent(&ev)) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window))) {
                    running = false;
                } else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data) {
                    queue.push_back(fs_path_from_utf8(ev.drop.data));
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        {
            std::lock_guard<std::mutex> lock(files_pick.mutex);
            if (files_pick.has_value) {
                for (const auto& s : files_pick.paths) queue.push_back(fs_path_from_utf8(s));
                files_pick.has_value = false;
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(out_pick.mutex);
            if (out_pick.has_value) {
                out_dir = fs_path_from_utf8(out_pick.paths.front());
                out_pick.has_value = false;
                needs_redraw = true;
            }
        }

        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("ConvertRoot", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Offline Batch Image Compressor & EXIF/GPS Stripper";
            hb::ui::draw_brand_header("Convert", sub.c_str(), hb::ui::kAccentConvert, portable, dark);
        }

        if (ImGui::Button("Add Images...")) {
            static constexpr SDL_DialogFileFilter kImg[] = {{"Images", "jpg;jpeg;png;bmp"}, {"All files", "*"}};
            SDL_ShowOpenFileDialog(on_picked, &files_pick, window, kImg, 2, nullptr, true);
        }
        hb::ui::same_line_wrap(120.0f, 6.0f);
        if (ImGui::Button("Output Folder...")) {
            SDL_ShowOpenFolderDialog(on_picked, &out_pick, window, nullptr, false);
        }
        hb::ui::same_line_wrap(60.0f, 6.0f);
        if (ImGui::Button("Clear")) { queue.clear(); results.clear(); }
        hb::ui::same_line_wrap(96.0f, 6.0f);
        ImGui::BeginDisabled(queue.empty());
        ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
        if (ImGui::Button("Convert All")) {
            opts.max_dimension = kMaxDims[max_dim_idx];
            opts.target_max_bytes = kTargetSizes[target_sz_idx];
            results.clear();
            std::uint64_t saved = 0;
            int ok_cnt = 0;
            for (const auto& f : queue) {
                auto r = hb::convert::convert_image(f, out_dir, opts);
                if (r.ok) {
                    ++ok_cnt;
                    if (r.bytes_before > r.bytes_after) saved += (r.bytes_before - r.bytes_after);
                }
                results.push_back(std::move(r));
            }
            toast = "Converted " + std::to_string(ok_cnt) + "/" + std::to_string(queue.size()) +
                    " images - saved " + hb::format_bytes(saved) + " (oriented, EXIF/GPS stripped).";
        }
        ImGui::PopStyleColor(2);
        ImGui::EndDisabled();

        int fmt_i = static_cast<int>(opts.format);
        ImGui::SetNextItemWidth(175.0f);
        if (ImGui::Combo("Format", &fmt_i, kFmtLabels, 3)) opts.format = static_cast<hb::convert::OutputFormat>(fmt_i);
        hb::ui::same_line_wrap(180.0f, 8.0f);
        ImGui::SetNextItemWidth(115.0f);
        ImGui::Combo("Max Size", &max_dim_idx, kMaxDimLabels, 5);
        if (opts.format == hb::convert::OutputFormat::Jpg) {
            hb::ui::same_line_wrap(180.0f, 8.0f);
            ImGui::SetNextItemWidth(112.0f);
            ImGui::Combo("Target Size", &target_sz_idx, kTargetLabels, 5);
            if (target_sz_idx == 0) {
                hb::ui::same_line_wrap(165.0f, 8.0f);
                ImGui::SetNextItemWidth(105.0f);
                ImGui::SliderInt("Quality", &opts.jpg_quality, 30, 100);
            }
        }
        hb::ui::same_line_wrap(105.0f, 8.0f);
        ImGui::Checkbox("Keep Date", &opts.preserve_timestamps);
        hb::ui::same_line_wrap(110.0f, 8.0f);
        ImGui::Checkbox("Auto-Orient", &opts.auto_orient);

        if (!out_dir.empty()) ImGui::TextDisabled("Output: %s", out_dir.string().c_str());
        else ImGui::TextDisabled("Output: Next to source image (*_hb%s)", hb::convert::output_format_ext(opts.format));

        const float pane_h = std::max(120.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 6.0f);
        ImGui::BeginChild("ConvTablePane", ImVec2(0, pane_h), true);
        if (results.empty() && queue.empty()) {
            ImGui::TextDisabled("Click 'Add Images...' or drag & drop photos onto this window.");
        } else if (!results.empty()) {
            if (ImGui::BeginTable("ResTable", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch, 2.2f);
                ImGui::TableSetupColumn("Dimensions", ImGuiTableColumnFlags_WidthFixed, 165.0f);
                ImGui::TableSetupColumn("Before", ImGuiTableColumnFlags_WidthFixed, 85.0f);
                ImGui::TableSetupColumn("After", ImGuiTableColumnFlags_WidthFixed, 85.0f);
                ImGui::TableSetupColumn("Saved / Status", ImGuiTableColumnFlags_WidthFixed, 130.0f);
                ImGui::TableHeadersRow();
                for (const auto& r : results) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(r.src.filename().string().c_str());
                    ImGui::TableSetColumnIndex(1);
                    if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
                    ImGui::Text("%dx%d -> %dx%d", r.orig_w, r.orig_h, r.out_w, r.out_h);
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextUnformatted(hb::format_bytes(r.bytes_before).c_str());
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextUnformatted(hb::format_bytes(r.bytes_after).c_str());
                    if (hb::ui::fonts().mono) ImGui::PopFont();
                    ImGui::TableSetColumnIndex(4);
                    if (r.ok && r.bytes_before > 0) {
                        const double pct = 100.0 * (1.0 - static_cast<double>(r.bytes_after) / static_cast<double>(r.bytes_before));
                        ImGui::TextColored(ImVec4(0.28f, 0.82f, 0.48f, 1.0f), "%.0f%% smaller", pct);
                    } else if (r.ok) {
                        ImGui::TextColored(ImVec4(0.28f, 0.82f, 0.48f, 1.0f), "OK");
                    } else {
                        ImGui::TextColored(ImVec4(0.95f, 0.36f, 0.34f, 1.0f), "%s", r.error.c_str());
                    }
                }
                ImGui::EndTable();
            }
        } else {
            ImGui::Text("Queued: %zu image(s)", queue.size());
            for (const auto& q : queue) ImGui::BulletText("%s", q.filename().string().c_str());
        }
        ImGui::EndChild();

        ImGui::Separator();
        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "%s", toast.c_str());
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

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
