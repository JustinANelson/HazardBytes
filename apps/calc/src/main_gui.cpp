#include "hb/calc/calc.hpp"
#include "hb/portable.hpp"
#include "hb/ui/screenshot.hpp"
#include "hb/ui/theme.hpp"
#include "hb/version.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_sdlrenderer3.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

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
    std::string title = std::string("HazardBytes Calc v") + hb::kVersion + (portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), 820, 580, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 680, 500);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software") : nullptr;
    if (!renderer && window) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) { SDL_Quit(); return 1; }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    bool dark = true;
    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(dark, hb::ui::kAccentCalc);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    char expr[256] = "14 7 3/8 + 8 11 5/16";
    int prec_idx = 1; // 1/16
    static constexpr int kDenoms[] = {8, 16, 32, 64};
    static constexpr const char* kPrecLabels[] = {"1/8\"", "1/16\"", "1/32\"", "1/64\""};
    double last_inches = 0.0;
    std::string calc_err;
    std::vector<std::string> tape;

    auto eval_now = [&]() {
        double val = 0.0;
        std::string err;
        if (hb::calc::eval_imperial_expr(expr, val, &err)) {
            last_inches = val;
            calc_err.clear();
            tape.push_back(std::string(expr) + "  =  " + hb::calc::format_feet_inches(val, kDenoms[prec_idx]));
            if (tape.size() > 25) tape.erase(tape.begin());
        } else {
            calc_err = err;
        }
    };
    if (demo_verify) {
        eval_now();
        std::snprintf(expr, sizeof(expr), "24 0 - 3 6 1/3");
        eval_now();
    }

    int conc_mode = 0; // 0 = Slab, 1 = Sonotube / Cylinder
    float c_len = 24.0f, c_wid = 18.0f, c_depth = 4.0f, c_waste = 10.0f;
    float tube_dia = 12.0f, tube_depth_ft = 4.0f;
    int tube_count = 6;
    float lum_t = 2.0f, lum_w = 6.0f, lum_len = 12.0f;
    int lum_qty = 10;
    float s_rise = 108.0f, s_tread = 10.5f;
    float sl_rise = 4.0f, sl_run = 12.0f;
    float unit_ft = 10.0f;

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
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;
        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("CalcRoot", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Construction & Trades Calculator";
            hb::ui::draw_brand_header("Calc", sub.c_str(), hb::ui::kAccentCalc, portable, dark);
        }

        if (ImGui::BeginTabBar("CalcTabs")) {
            if (ImGui::BeginTabItem("Feet-Inch")) {
                ImGui::SetNextItemWidth(-196.0f);
                const bool enter = ImGui::InputTextWithHint("##expr", "e.g. 14 7 3/8 + 8 11 5/16  or  14.7.3/8", expr, sizeof(expr), ImGuiInputTextFlags_EnterReturnsTrue);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(84.0f);
                ImGui::Combo("##prec", &prec_idx, kPrecLabels, 4);
                ImGui::SameLine();
                if (ImGui::Button("Calculate", ImVec2(96, 0)) || enter) eval_now();

                if (!calc_err.empty()) {
                    ImGui::TextColored(hb::ui::err_fg(dark), "%s", calc_err.c_str());
                } else {
                    const auto fmt = hb::calc::format_feet_inches_detailed(last_inches, kDenoms[prec_idx]);
                    const ImVec2 card_pos = ImGui::GetCursorScreenPos();
                    const float card_w = ImGui::GetContentRegionAvail().x;
                    const float card_h = 70.0f;
                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 10.0f));
                    ImGui::BeginChild("CalcReadout", ImVec2(card_w, card_h), true,
                                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
                    if (hb::ui::fonts().display) ImGui::PushFont(hb::ui::fonts().display);
                    ImGui::TextColored(hb::ui::accent_fg(hb::ui::kAccentCalc, dark), "%s", fmt.text.c_str());
                    if (hb::ui::fonts().display) ImGui::PopFont();
                    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 66.0f);
                    ImGui::SetCursorPosY(21.0f);
                    if (ImGui::Button("Copy", ImVec2(60.0f, 0.0f))) ImGui::SetClipboardText(fmt.text.c_str());
                    ImGui::SetCursorPosY(44.0f);
                    if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
                    if (std::fabs(fmt.delta_inches) >= 0.001) {
                        ImGui::TextDisabled("%.3f ft  |  %.3f in  |  %.3f m  |  delta %+.3f\"",
                                            last_inches / 12.0, last_inches, last_inches * 0.0254, fmt.delta_inches);
                    } else {
                        ImGui::TextDisabled("%.3f ft  |  %.2f in  |  %.3f m",
                                            last_inches / 12.0, last_inches, last_inches * 0.0254);
                    }
                    if (hb::ui::fonts().mono) ImGui::PopFont();
                    ImGui::EndChild();
                    ImGui::PopStyleVar();
                    hb::ui::draw_card_accent_bar(card_pos, ImVec2(card_pos.x + card_w, card_pos.y + card_h), hb::ui::kAccentCalc, 4.0f);
                }
                ImGui::TextDisabled("Shorthand: 14 7 3/8  =  14'-7 3/8\"   |   14 7  =  14'-7\"   |   14.7.3/8  =  14'-7 3/8\"");

                ImGui::Spacing();
                ImGui::TextDisabled("TAPE HISTORY");
                ImGui::BeginChild("Tape", ImVec2(0, 0), true);
                if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
                for (auto it = tape.rbegin(); it != tape.rend(); ++it) ImGui::TextUnformatted(it->c_str());
                if (hb::ui::fonts().mono) ImGui::PopFont();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Concrete")) {
                ImGui::RadioButton("Rectangular Slab / Footing", &conc_mode, 0);
                ImGui::SameLine(0.0f, 16.0f);
                ImGui::RadioButton("Sonotube / Cylinder Piers", &conc_mode, 1);
                ImGui::Separator();
                hb::calc::ConcreteResult r{};
                if (conc_mode == 0) {
                    ImGui::InputFloat("Length (ft)", &c_len, 1.0f, 5.0f, "%.2f");
                    ImGui::InputFloat("Width (ft)", &c_wid, 1.0f, 5.0f, "%.2f");
                    ImGui::InputFloat("Depth / Thickness (in)", &c_depth, 0.5f, 2.0f, "%.2f");
                    ImGui::InputFloat("Waste (%)", &c_waste, 1.0f, 5.0f, "%.1f");
                    r = hb::calc::calc_concrete(c_len, c_wid, c_depth, c_waste);
                } else {
                    ImGui::InputFloat("Tube Diameter (in)", &tube_dia, 1.0f, 4.0f, "%.1f");
                    ImGui::InputFloat("Depth / Height (ft)", &tube_depth_ft, 0.5f, 1.0f, "%.2f");
                    ImGui::InputInt("Pier Count", &tube_count);
                    if (tube_count < 1) tube_count = 1;
                    ImGui::InputFloat("Waste (%)", &c_waste, 1.0f, 5.0f, "%.1f");
                    r = hb::calc::calc_sonotube_concrete(tube_dia, tube_depth_ft, tube_count, c_waste);
                }
                ImGui::Separator();
                ImGui::Text("Volume: %.2f cu ft  |  %.2f cu yd", r.cubic_feet, r.cubic_yards);
                ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark),
                                   "Order (incl. %.0f%% waste): %.2f cubic yards", c_waste, r.cubic_yards_with_waste);
                ImGui::Text("Pre-mix bags: %d (80 lb)  or  %d (60 lb)", r.bags_80lb, r.bags_60lb);
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Lumber")) {
                ImGui::InputFloat("Nominal Thickness (in)", &lum_t, 0.5f, 1.0f, "%.2f");
                ImGui::InputFloat("Nominal Width (in)", &lum_w, 1.0f, 2.0f, "%.2f");
                ImGui::InputFloat("Board Length (ft)", &lum_len, 1.0f, 2.0f, "%.2f");
                ImGui::InputInt("Quantity", &lum_qty);
                if (lum_qty < 1) lum_qty = 1;
                const double bf_each = hb::calc::calc_board_feet(lum_t, lum_w, lum_len, 1);
                const double bf_tot = hb::calc::calc_board_feet(lum_t, lum_w, lum_len, lum_qty);
                ImGui::Separator();
                ImGui::Text("Per board: %.2f board feet", bf_each);
                ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark),
                                   "Total (%d boards): %.2f board feet  (%.2f linear ft)",
                                   lum_qty, bf_tot, lum_len * static_cast<float>(lum_qty));
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Stairs & Slope")) {
                ImGui::Text("Stair Calculator");
                ImGui::InputFloat("Total Rise (in)", &s_rise, 1.0f, 6.0f, "%.2f");
                ImGui::InputFloat("Tread Run (in)", &s_tread, 0.25f, 1.0f, "%.2f");
                const auto st = hb::calc::calc_stairs(s_rise, s_tread);
                ImGui::Text("Risers: %d @ %.3f\"  |  Treads: %d  |  Total Run: %s",
                            st.risers, st.riser_in, st.treads, hb::calc::format_feet_inches(st.total_run_in).c_str());
                ImGui::TextColored(st.code_ok ? ImVec4(0.35f, 0.85f, 0.56f, 1.0f) : ImVec4(0.95f, 0.65f, 0.25f, 1.0f),
                                   "Stringer: %s  |  %s", hb::calc::format_feet_inches(st.stringer_in).c_str(),
                                   st.code_ok ? "Typical IRC OK" : "Check IRC max 7-3/4\" rise / min 10\" tread");
                ImGui::Separator();
                ImGui::Text("Slope / Roof Pitch");
                ImGui::InputFloat("Rise", &sl_rise, 0.5f, 1.0f, "%.2f");
                ImGui::InputFloat("Run", &sl_run, 1.0f, 2.0f, "%.2f");
                const auto sl = hb::calc::calc_slope(sl_rise, sl_run);
                ImGui::Text("Pitch: %.2f : 12  |  Angle: %.2f deg  |  Grade: %.2f%%  |  Hypotenuse: %.3f",
                            sl.pitch_per_12, sl.angle_deg, sl.grade_pct, sl.rafter_len);
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Units")) {
                ImGui::InputFloat("Feet", &unit_ft, 1.0f, 10.0f, "%.3f");
                ImGui::Separator();
                ImGui::Text("Inches: %.3f in", unit_ft * 12.0f);
                ImGui::Text("Meters: %.4f m", unit_ft * 0.3048f);
                ImGui::Text("Millimeters: %.1f mm", unit_ft * 304.8f);
                ImGui::Text("Yards: %.4f yd", unit_ft / 3.0f);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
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
