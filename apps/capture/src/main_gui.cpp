#include "hb/capture/capture.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
#include "hb/ui/dialogs.hpp"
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
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <mutex>
#include <utility>
#include <string>
#include <string_view>
#include <vector>

namespace {

enum class CapTool : int {
    Pan = 0,
    Crop = 1,
    Arrow = 2,
    Box = 3,
    Highlight = 4,
    Step = 5,
    Text = 6,
    Pixelate = 7,
    Blur = 8,
};

struct ColorPreset {
    const char* name;
    std::uint32_t rgba;
};

constexpr ColorPreset kColors[] = {
    {"Red",   0xE11D48FFu},
    {"Amber", 0xF5A623FFu},
    {"Blue",  0x2563EBFFu},
    {"Green", 0x16A34AFFu},
    {"Black", 0x141312FFu},
    {"White", 0xF4F2ECFFu},
};

struct PendingSavePick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_save_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* p = static_cast<PendingSavePick*>(userdata);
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

hb::capture::CaptureImage make_demo_canvas() {
    hb::capture::CaptureImage img;
    img.width = 960;
    img.height = 540;
    img.rgba.assign(static_cast<std::size_t>(img.width) * img.height * 4u, 255);
    auto fill_rect = [&](int x0, int y0, int x1, int y1, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        for (int y = std::max(0, y0); y < std::min(img.height, y1); ++y) {
            for (int x = std::max(0, x0); x < std::min(img.width, x1); ++x) {
                auto* p = img.rgba.data() + (static_cast<std::size_t>(y) * img.width + x) * 4u;
                p[0] = r; p[1] = g; p[2] = b; p[3] = 255;
            }
        }
    };
    fill_rect(0, 0, 960, 540, 34, 38, 46);
    fill_rect(24, 24, 936, 78, 22, 25, 30);
    fill_rect(24, 96, 300, 512, 46, 51, 61);
    fill_rect(322, 96, 936, 290, 46, 51, 61);
    fill_rect(322, 310, 936, 512, 46, 51, 61);
    // Bright panel cards simulating UI content to annotate & redact
    fill_rect(48, 128, 276, 178, 72, 79, 92);
    fill_rect(48, 198, 276, 248, 72, 79, 92);
    fill_rect(48, 268, 276, 318, 72, 79, 92);
    fill_rect(352, 130, 906, 260, 232, 234, 238);
    fill_rect(352, 346, 612, 476, 218, 222, 228);
    fill_rect(638, 346, 906, 476, 218, 222, 228);
    // Secret credential stripe inside lower-left card (redacted by Pixelate demo annotation)
    for (int i = 0; i < 12; ++i) {
        fill_rect(376 + i * 18, 400, 388 + i * 18, 422, (i % 2) ? 20 : 210, (i % 3) ? 45 : 180, 60);
    }
    return img;
}

SDL_Texture* upload_rgba_texture(SDL_Renderer* renderer, const hb::capture::CaptureImage& img) {
    if (img.empty()) return nullptr;
    SDL_Texture* tx = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888,
                                        SDL_TEXTUREACCESS_STATIC, img.width, img.height);
    if (tx) SDL_UpdateTexture(tx, nullptr, img.rgba.data(), img.width * 4);
    return tx;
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
    const auto prefs_path = hb::resolve_config_dir("Capture", portable) / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    bool dark = prefs.get_bool("dark_theme", true);
    int delay_idx = std::clamp(prefs.get_int("delay_idx", 0), 0, 2);
    const int init_w = std::clamp(prefs.get_int("win_w", 1120), 860, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 720), 560, 1600);

    std::string screenshot_path;
    bool demo_verify = false;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") demo_verify = true;
        else if (a == "--light") dark = false;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    PendingSavePick save_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Capture v") + hb::kVersion + (portable ? " [Portable]" : "");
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
    hb::ui::apply_theme(dark, hb::ui::kAccentCapture);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    hb::capture::CaptureImage base_img;
    std::vector<hb::capture::Annotation> annots;
    std::vector<std::vector<hb::capture::Annotation>> undo_stack;
    std::vector<std::vector<hb::capture::Annotation>> redo_stack;
    SDL_Texture* canvas_tex = nullptr;
    bool tex_dirty = true;
    std::uint32_t next_id = 1;
    int next_step = 1;

    CapTool tool = CapTool::Arrow;
    int color_idx = 0;
    float stroke_w = 3.0f;
    char text_buf[128] = "CHECK THIS";
    bool pin_top = false;
    bool open_shortcuts = false;
    float zoom = 1.0f;
    ImVec2 pan(0.0f, 0.0f);
    bool fit_pending = true;
    bool dragging = false;
    float drag_x0 = 0, drag_y0 = 0, drag_x1 = 0, drag_y1 = 0;
    std::string toast = "Click Region Snip, Full Screen, or From Clipboard - annotate, redact & copy offline.";

    bool unsaved = false;
    auto push_undo = [&]() {
        unsaved = true;
        undo_stack.push_back(annots);
        if (undo_stack.size() > 40) undo_stack.erase(undo_stack.begin());
        redo_stack.clear();
    };

    auto rebuild_tex = [&]() {
        if (canvas_tex) { SDL_DestroyTexture(canvas_tex); canvas_tex = nullptr; }
        if (!base_img.empty()) {
            const auto flat = hb::capture::flatten_annotations(base_img, annots);
            canvas_tex = upload_rgba_texture(renderer, flat);
        }
        tex_dirty = false;
    };

    static constexpr int kDelays[] = {0, 2, 5};
    static constexpr const char* kDelayLabels[] = {"0s", "2s", "5s"};

    auto do_capture = [&](bool start_crop) {
        SDL_HideWindow(window);
        const int ms = kDelays[delay_idx] * 1000 + 180;
        SDL_Delay(ms);
        auto cap = hb::capture::capture_virtual_screen();
        SDL_ShowWindow(window);
        SDL_RaiseWindow(window);
        if (!cap.empty()) {
            base_img = std::move(cap);
            annots.clear();
            undo_stack.clear();
            redo_stack.clear();
            next_step = 1;
            tex_dirty = true;
            fit_pending = true;
            tool = start_crop ? CapTool::Crop : CapTool::Arrow;
            toast = start_crop ? "Drag a rectangle to crop your snip region." : "Captured virtual desktop.";
        } else {
            toast = "Screen capture failed.";
        }
    };

    if (demo_verify) {
        base_img = make_demo_canvas();
        annots.push_back({next_id++, hb::capture::AnnotKind::Box, 352, 130, 906, 260, kColors[0].rgba, 4.0f, 1, ""});
        annots.push_back({next_id++, hb::capture::AnnotKind::Highlight, 48, 128, 276, 178, kColors[1].rgba, 3.0f, 1, ""});
        annots.push_back({next_id++, hb::capture::AnnotKind::Arrow, 280, 152, 348, 185, kColors[0].rgba, 4.0f, 1, ""});
        annots.push_back({next_id++, hb::capture::AnnotKind::Pixelate, 366, 386, 598, 438, kColors[4].rgba, 3.5f, 1, ""});
        annots.push_back({next_id++, hb::capture::AnnotKind::StepPin, 352, 130, 352, 130, kColors[0].rgba, 4.0f, next_step++, ""});
        annots.push_back({next_id++, hb::capture::AnnotKind::StepPin, 366, 386, 366, 386, kColors[1].rgba, 4.0f, next_step++, ""});
        annots.push_back({next_id++, hb::capture::AnnotKind::Text, 660, 392, 660, 392, kColors[1].rgba, 3.0f, 1, "VERIFIED"});
        toast = "Demo canvas: Arrow, Box, Highlight, Pixelate redact, Step Pins & Text (100% offline).";
    }

    static constexpr hb::ui::ShortcutEntry kShortcuts[] = {
        {"Ctrl+C", "Flatten & copy image to clipboard"},
        {"Ctrl+S", "Save flattened PNG"},
        {"Ctrl+Z / Ctrl+Y", "Undo / Redo annotation"},
        {"Wheel", "Zoom in / out"},
        {"F1", "Show keyboard shortcuts"},
    };

    // Marks that were neither copied nor saved are only thrown away after asking.
    std::function<void()> ask_discard, discard_action;
    auto replacing = [&](std::function<void()> action) {
        if (unsaved && !annots.empty()) ask_discard = std::move(action);
        else action();
    };

    bool running = true, needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 6, frame_counter = 0;

    while (running) {
        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : (idle_frames > 0 ? SDL_WaitEventTimeout(&ev, 16) : SDL_WaitEvent(&ev));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window))) {
                    if (screenshot_path.empty()) replacing([&] { running = false; });
                    else running = false;
                } else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        {
            std::lock_guard<std::mutex> lock(save_pick.mutex);
            if (save_pick.has_value) {
                const std::string sp = std::move(save_pick.path);
                save_pick.has_value = false;
                if (hb::capture::save_capture_png(base_img, annots, sp)) {
                    toast = "Saved PNG: " + sp;
                    unsaved = false;
                } else {
                    toast = "Save PNG failed.";
                }
                needs_redraw = true;
            }
        }

        if (tex_dirty) rebuild_tex();
        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        if (!io.WantTextInput) {
            if (ImGui::IsKeyPressed(ImGuiKey_F1)) open_shortcuts = true;
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z) && !undo_stack.empty()) {
                redo_stack.push_back(annots);
                annots = std::move(undo_stack.back());
                undo_stack.pop_back();
                unsaved = true;
                tex_dirty = true;
            }
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y) && !redo_stack.empty()) {
                undo_stack.push_back(annots);
                annots = std::move(redo_stack.back());
                redo_stack.pop_back();
                unsaved = true;
                tex_dirty = true;
            }
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_C) && !base_img.empty()) {
                const auto flat = hb::capture::flatten_annotations(base_img, annots);
                const bool copied = hb::capture::copy_image_to_clipboard(flat);
                toast = copied ? "Copied annotated image to clipboard!" : "Clipboard copy failed.";
                if (copied) unsaved = false;
            }
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S) && !base_img.empty()) {
                static constexpr SDL_DialogFileFilter kPng[] = {{"PNG Image", "png"}, {"All files", "*"}};
                hb::ui::show_save_dialog(on_save_picked, &save_pick, window, kPng, 2, "capture.png");
            }
        }

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("CaptureRoot", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Fast Offline Snip, Annotate & Redact";
            hb::ui::draw_brand_header("Capture", sub.c_str(), hb::ui::kAccentCapture, portable, dark);
        }

        // Row 1: Capture & Output actions
        ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
        if (ImGui::Button("Region Snip")) replacing([&] { do_capture(true); });
        ImGui::PopStyleColor(2);
        hb::ui::same_line_wrap(92.0f, 6.0f);
        if (ImGui::Button("Full Screen")) replacing([&] { do_capture(false); });
        hb::ui::same_line_wrap(70.0f, 6.0f);
        ImGui::SetNextItemWidth(58.0f);
        ImGui::Combo("##delay", &delay_idx, kDelayLabels, 3);
        hb::ui::same_line_wrap(112.0f, 6.0f);
        if (ImGui::Button("From Clipboard")) replacing([&] {
            hb::capture::CaptureImage cb;
            if (hb::capture::read_image_from_clipboard(cb)) {
                base_img = std::move(cb);
                annots.clear(); undo_stack.clear(); redo_stack.clear(); next_step = 1;
                tex_dirty = true; fit_pending = true;
                toast = "Loaded image from clipboard.";
            } else {
                toast = "No image found in clipboard.";
            }
        });
        hb::ui::same_line_wrap(100.0f, 6.0f);
        ImGui::BeginDisabled(base_img.empty());
        if (ImGui::Button("Copy (Ctrl+C)")) {
            const auto flat = hb::capture::flatten_annotations(base_img, annots);
            const bool copied = hb::capture::copy_image_to_clipboard(flat);
            toast = copied ? "Copied image to clipboard!" : "Clipboard copy failed.";
            if (copied) unsaved = false;
        }
        hb::ui::same_line_wrap(88.0f, 6.0f);
        if (ImGui::Button("Save PNG")) {
            static constexpr SDL_DialogFileFilter kPng[] = {{"PNG Image", "png"}, {"All files", "*"}};
            hb::ui::show_save_dialog(on_save_picked, &save_pick, window, kPng, 2, "capture.png");
        }
        ImGui::EndDisabled();
        hb::ui::same_line_wrap(72.0f, 6.0f);
        if (pin_top) {
            ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
        }
        if (ImGui::Button("Pin Top")) {
            pin_top = !pin_top;
            SDL_SetWindowAlwaysOnTop(window, pin_top);
        }
        if (pin_top) ImGui::PopStyleColor(2);

        // Row 2: Annotation tools, colors & undo/redo
        auto tool_btn = [&](const char* lbl, CapTool t) {
            const bool act = (tool == t);
            if (act) {
                ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
            }
            if (hb::ui::compact_button(lbl)) tool = t;
            if (act) ImGui::PopStyleColor(2);
            ImGui::SameLine(0.0f, 4.0f);
        };
        tool_btn("Pan", CapTool::Pan);
        tool_btn("Crop", CapTool::Crop);
        tool_btn("Arrow", CapTool::Arrow);
        tool_btn("Box", CapTool::Box);
        tool_btn("Highlight", CapTool::Highlight);
        tool_btn("Step", CapTool::Step);
        tool_btn("Text", CapTool::Text);
        tool_btn("Pixelate", CapTool::Pixelate);
        tool_btn("Blur", CapTool::Blur);

        ImGui::TextDisabled("|");
        ImGui::SameLine(0.0f, 5.0f);
        for (int ci = 0; ci < static_cast<int>(std::size(kColors)); ++ci) {
            ImGui::PushID(ci);
            const std::uint32_t c = kColors[ci].rgba;
            const ImVec4 cv(((c >> 24) & 0xFFu) / 255.0f, ((c >> 16) & 0xFFu) / 255.0f,
                            ((c >> 8) & 0xFFu) / 255.0f, 1.0f);
            if (ImGui::ColorButton(kColors[ci].name, cv, ImGuiColorEditFlags_NoTooltip, ImVec2(17, 17))) {
                color_idx = ci;
            }
            if (ci == color_idx) {
                ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                                    IM_COL32(255, 255, 255, 255), 2.0f, 0, 2.0f);
            }
            ImGui::PopID();
            ImGui::SameLine(0.0f, 3.0f);
        }
        ImGui::SetNextItemWidth(80.0f);
        ImGui::SliderFloat("##sw", &stroke_w, 1.5f, 10.0f, "%.1f");
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::BeginDisabled(undo_stack.empty());
        if (hb::ui::compact_button("Undo")) {
            redo_stack.push_back(annots);
            annots = std::move(undo_stack.back());
            undo_stack.pop_back();
            unsaved = true;
            tex_dirty = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0.0f, 3.0f);
        ImGui::BeginDisabled(redo_stack.empty());
        if (hb::ui::compact_button("Redo")) {
            undo_stack.push_back(annots);
            annots = std::move(redo_stack.back());
            redo_stack.pop_back();
            unsaved = true;
            tex_dirty = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0.0f, 3.0f);
        if (hb::ui::compact_button("Clear")) {
            if (!annots.empty()) { push_undo(); annots.clear(); next_step = 1; tex_dirty = true; }
        }
        if (tool == CapTool::Text) {
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::SetNextItemWidth(130.0f);
            ImGui::InputTextWithHint("##txt", "Annotation text...", text_buf, sizeof(text_buf));
        }

        // Canvas
        const float canvas_h = std::max(120.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 6.0f);
        ImGui::BeginChild("CapCanvas", ImVec2(0, canvas_h), true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        if (base_img.empty() || !canvas_tex) {
            ImGui::TextDisabled("No capture yet. Click 'Region Snip', 'Full Screen', or 'From Clipboard'.");
        } else {
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            if (fit_pending && base_img.width > 0 && base_img.height > 0) {
                zoom = std::min(1.0f, std::min((avail.x - 16.0f) / base_img.width,
                                               (avail.y - 16.0f) / base_img.height));
                zoom = std::max(0.1f, zoom);
                pan = ImVec2(0, 0);
                fit_pending = false;
            }
            const ImVec2 area_pos = ImGui::GetCursorScreenPos();
            ImGui::InvisibleButton("##cap_area", avail);
            const bool hovered = ImGui::IsItemHovered();
            if (hovered && std::fabs(io.MouseWheel) > 0.01f) {
                zoom = std::clamp(zoom * (io.MouseWheel > 0 ? 1.15f : 0.87f), 0.1f, 8.0f);
            }

            const float dw = base_img.width * zoom;
            const float dh = base_img.height * zoom;
            const ImVec2 origin(area_pos.x + (avail.x - dw) * 0.5f + pan.x,
                                area_pos.y + (avail.y - dh) * 0.5f + pan.y);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddImage(reinterpret_cast<ImTextureID>(canvas_tex), origin, ImVec2(origin.x + dw, origin.y + dh));
            dl->AddRect(origin, ImVec2(origin.x + dw, origin.y + dh), IM_COL32(245, 166, 35, 160), 0.0f, 0, 1.0f);

            const float ix = std::clamp((io.MousePos.x - origin.x) / zoom, 0.0f, static_cast<float>(base_img.width));
            const float iy = std::clamp((io.MousePos.y - origin.y) / zoom, 0.0f, static_cast<float>(base_img.height));

            if (tool == CapTool::Pan) {
                if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
                    pan.x += io.MouseDelta.x;
                    pan.y += io.MouseDelta.y;
                }
            } else {
                if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    if (tool == CapTool::Step) {
                        push_undo();
                        annots.push_back({next_id++, hb::capture::AnnotKind::StepPin, ix, iy, ix, iy,
                                          kColors[color_idx].rgba, stroke_w, next_step++, ""});
                        tex_dirty = true;
                    } else if (tool == CapTool::Text && text_buf[0] != '\0') {
                        push_undo();
                        annots.push_back({next_id++, hb::capture::AnnotKind::Text, ix, iy, ix, iy,
                                          kColors[color_idx].rgba, stroke_w, 1, text_buf});
                        tex_dirty = true;
                    } else {
                        dragging = true;
                        drag_x0 = drag_x1 = ix;
                        drag_y0 = drag_y1 = iy;
                    }
                }
                if (dragging && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    drag_x1 = ix;
                    drag_y1 = iy;
                    const ImVec2 p0(origin.x + std::min(drag_x0, drag_x1) * zoom, origin.y + std::min(drag_y0, drag_y1) * zoom);
                    const ImVec2 p1(origin.x + std::max(drag_x0, drag_x1) * zoom, origin.y + std::max(drag_y0, drag_y1) * zoom);
                    if (tool == CapTool::Arrow) {
                        dl->AddLine(ImVec2(origin.x + drag_x0 * zoom, origin.y + drag_y0 * zoom),
                                    ImVec2(origin.x + drag_x1 * zoom, origin.y + drag_y1 * zoom),
                                    IM_COL32(245, 166, 35, 255), 2.5f);
                    } else {
                        dl->AddRect(p0, p1, IM_COL32(245, 166, 35, 255), 0.0f, 0, 2.0f);
                    }
                }
                if (dragging && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                    dragging = false;
                    const float rx0 = std::min(drag_x0, drag_x1), ry0 = std::min(drag_y0, drag_y1);
                    const float rx1 = std::max(drag_x0, drag_x1), ry1 = std::max(drag_y0, drag_y1);
                    if (tool == CapTool::Crop && (rx1 - rx0) >= 8.0f && (ry1 - ry0) >= 8.0f) {
                        base_img = hb::capture::crop_image(base_img, static_cast<int>(rx0), static_cast<int>(ry0),
                                                           static_cast<int>(rx1 - rx0), static_cast<int>(ry1 - ry0));
                        // The marks stay where they were on the picture. Dropping them would uncover whatever
                        // was blurred or pixelated.
                        hb::capture::move_annotations(annots, -std::floor(rx0), -std::floor(ry0));
                        unsaved = true;
                        undo_stack.clear(); redo_stack.clear();
                        tex_dirty = true; fit_pending = true; tool = CapTool::Arrow;
                        toast = "Cropped to " + std::to_string(base_img.width) + "x" + std::to_string(base_img.height);
                    } else if (std::hypot(drag_x1 - drag_x0, drag_y1 - drag_y0) >= 4.0f) {
                        push_undo();
                        hb::capture::AnnotKind kind = hb::capture::AnnotKind::Arrow;
                        if (tool == CapTool::Box) kind = hb::capture::AnnotKind::Box;
                        else if (tool == CapTool::Highlight) kind = hb::capture::AnnotKind::Highlight;
                        else if (tool == CapTool::Pixelate) kind = hb::capture::AnnotKind::Pixelate;
                        else if (tool == CapTool::Blur) kind = hb::capture::AnnotKind::Blur;
                        annots.push_back({next_id++, kind, drag_x0, drag_y0, drag_x1, drag_y1,
                                          kColors[color_idx].rgba, stroke_w, 1, ""});
                        tex_dirty = true;
                    }
                }
            }
        }
        ImGui::EndChild();

        ImGui::Separator();
        ImGui::TextDisabled("%dx%d  |  %d%%  |  %zu annotation(s)  |  ",
                            base_img.width, base_img.height, static_cast<int>(zoom * 100.0f), annots.size());
        ImGui::SameLine();
        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "%s", toast.c_str());

        if (ask_discard) {
            discard_action = std::exchange(ask_discard, nullptr);
            ImGui::OpenPopup("Discard marks?");
        }
        if (ImGui::BeginPopupModal("Discard marks?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("The marks on this picture were not saved or copied.");
            ImGui::Spacing();
            if (ImGui::Button("Discard them", ImVec2(130, 0))) {
                ImGui::CloseCurrentPopup();
                std::exchange(discard_action, nullptr)();
            }
            ImGui::SameLine();
            if (ImGui::Button("Keep working", ImVec2(130, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        hb::ui::draw_shortcuts_modal(open_shortcuts, "Capture", kShortcuts, std::size(kShortcuts));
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

    if (canvas_tex) SDL_DestroyTexture(canvas_tex);
    if (screenshot_path.empty()) {
        prefs.set_bool("dark_theme", dark);
        prefs.set_int("delay_idx", delay_idx);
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
