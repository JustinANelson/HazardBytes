#include "hb/ui/theme.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <filesystem>

namespace hb::ui {
namespace {

ThemeFonts g_fonts{};

ImVec4 clamp_rgb(ImVec4 c, float a = 1.0f) {
    return ImVec4(std::clamp(c.x, 0.0f, 1.0f),
                  std::clamp(c.y, 0.0f, 1.0f),
                  std::clamp(c.z, 0.0f, 1.0f),
                  std::clamp(a, 0.0f, 1.0f));
}

ImVec4 scale_rgb(ImVec4 c, float s, float a = 1.0f) {
    return clamp_rgb(ImVec4(c.x * s, c.y * s, c.z * s, a), a);
}

ImVec4 mix_rgb(ImVec4 a, ImVec4 b, float t, float alpha = 1.0f) {
    const float u = 1.0f - t;
    return clamp_rgb(ImVec4(a.x * u + b.x * t, a.y * u + b.y * t, a.z * u + b.z * t, alpha), alpha);
}

ImFont* try_load_font(ImGuiIO& io, const char* const* candidates, std::size_t count, float px) {
#ifdef _WIN32
    for (std::size_t i = 0; i < count; ++i) {
        std::error_code ec;
        if (std::filesystem::exists(candidates[i], ec) && !ec) {
            if (ImFont* f = io.Fonts->AddFontFromFileTTF(candidates[i], px)) {
                return f;
            }
        }
    }
#else
    (void)io; (void)candidates; (void)count; (void)px;
#endif
    return nullptr;
}

} // namespace

const ThemeFonts& fonts() {
    return g_fonts;
}

ImVec4 accent_fg(ImVec4 accent, bool dark) {
    return dark ? mix_rgb(accent, ImVec4(1.0f, 1.0f, 1.0f, 1.0f), 0.10f)
                : scale_rgb(accent, 0.56f);
}

ImVec4 muted_fg(bool dark) {
    return dark ? ImVec4(0.557f, 0.541f, 0.510f, 1.00f)  // #8E8A82 warm carbon muted
                : ImVec4(0.361f, 0.345f, 0.314f, 1.00f); // #5C5850 warm vellum muted
}

ImVec4 ok_fg(bool dark) {
    return dark ? ImVec4(0.420f, 0.760f, 0.490f, 1.00f)
                : ImVec4(0.145f, 0.455f, 0.235f, 1.00f);
}

ImVec4 warn_fg(bool dark) {
    return dark ? ImVec4(0.961f, 0.686f, 0.220f, 1.00f)
                : ImVec4(0.580f, 0.360f, 0.025f, 1.00f);
}

ImVec4 err_fg(bool dark) {
    return dark ? ImVec4(0.910f, 0.390f, 0.340f, 1.00f)
                : ImVec4(0.680f, 0.165f, 0.145f, 1.00f);
}

void get_clear_rgb(bool dark, unsigned char& r, unsigned char& g, unsigned char& b) {
    if (dark) { r = 20; g = 19; b = 18; }       // #141312 Machined Carbon
    else      { r = 221; g = 218; b = 209; }    // #DDDAD1 Warm Vellum
}

void apply_theme(bool dark, ImVec4 accent) {
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.ChildRounding = 2.0f;
    style.FrameRounding = 2.0f;
    style.PopupRounding = 2.0f;
    style.ScrollbarRounding = 2.0f;
    style.GrabRounding = 2.0f;
    style.TabRounding = 2.0f;

    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.TabBorderSize = 0.0f;
    style.TabBarBorderSize = 1.0f;
    style.TabBarOverlineSize = 2.0f;

    style.WindowPadding = ImVec2(12.0f, 10.0f);
    style.FramePadding = ImVec2(10.0f, 6.0f);
    style.ItemSpacing = ImVec2(8.0f, 7.0f);
    style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
    style.CellPadding = ImVec2(8.0f, 5.0f);
    style.ScrollbarSize = 11.0f;
    style.GrabMinSize = 10.0f;

    ImVec4* c = style.Colors;
    if (dark) {
        ImGui::StyleColorsDark(&style);
        const ImVec4 bg_win   = ImVec4(0.078f, 0.075f, 0.071f, 1.00f); // #141312 Machined Carbon
        const ImVec4 bg_panel = ImVec4(0.110f, 0.106f, 0.098f, 1.00f); // #1C1B19
        const ImVec4 bg_well  = ImVec4(0.055f, 0.051f, 0.047f, 1.00f); // #0E0D0C
        const ImVec4 border   = ImVec4(0.192f, 0.184f, 0.169f, 1.00f); // #312F2B

        c[ImGuiCol_Text] = ImVec4(0.929f, 0.918f, 0.894f, 1.00f);      // #EDEAE4
        c[ImGuiCol_TextDisabled] = muted_fg(true);
        c[ImGuiCol_WindowBg] = bg_win;
        c[ImGuiCol_ChildBg] = bg_panel;
        c[ImGuiCol_PopupBg] = ImVec4(0.094f, 0.090f, 0.082f, 0.99f);   // #181715
        c[ImGuiCol_Border] = border;
        c[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);

        c[ImGuiCol_FrameBg] = bg_well;
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.141f, 0.133f, 0.122f, 1.00f);
        c[ImGuiCol_FrameBgActive] = mix_rgb(bg_well, accent, 0.22f);

        c[ImGuiCol_TitleBg] = bg_well;
        c[ImGuiCol_TitleBgActive] = bg_well;
        c[ImGuiCol_MenuBarBg] = bg_panel;

        c[ImGuiCol_Button] = ImVec4(0.141f, 0.133f, 0.122f, 1.00f);    // #24221F
        c[ImGuiCol_ButtonHovered] = mix_rgb(ImVec4(0.184f, 0.173f, 0.157f, 1.0f), accent, 0.22f);
        c[ImGuiCol_ButtonActive] = mix_rgb(bg_panel, accent, 0.45f);

        c[ImGuiCol_CheckMark] = accent;
        c[ImGuiCol_SliderGrab] = scale_rgb(accent, 0.88f);
        c[ImGuiCol_SliderGrabActive] = accent;

        c[ImGuiCol_Tab] = bg_win;
        c[ImGuiCol_TabHovered] = mix_rgb(bg_panel, accent, 0.22f);
        c[ImGuiCol_TabSelected] = bg_panel;
        c[ImGuiCol_TabSelectedOverline] = accent;
        c[ImGuiCol_TabDimmed] = bg_win;
        c[ImGuiCol_TabDimmedSelected] = bg_panel;
        c[ImGuiCol_TabDimmedSelectedOverline] = scale_rgb(accent, 0.65f);

        c[ImGuiCol_Header] = mix_rgb(bg_panel, accent, 0.22f);
        c[ImGuiCol_HeaderHovered] = mix_rgb(bg_panel, accent, 0.32f);
        c[ImGuiCol_HeaderActive] = mix_rgb(bg_panel, accent, 0.45f);

        c[ImGuiCol_Separator] = border;
        c[ImGuiCol_SeparatorHovered] = scale_rgb(accent, 0.82f);
        c[ImGuiCol_SeparatorActive] = accent;

        c[ImGuiCol_TableHeaderBg] = bg_well;
        c[ImGuiCol_TableBorderStrong] = border;
        c[ImGuiCol_TableBorderLight] = ImVec4(0.145f, 0.137f, 0.125f, 1.00f);
        c[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(1.00f, 0.98f, 0.92f, 0.024f);

        c[ImGuiCol_ScrollbarBg] = bg_well;
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.247f, 0.235f, 0.212f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered] = mix_rgb(ImVec4(0.30f, 0.285f, 0.26f, 1.0f), accent, 0.32f);
        c[ImGuiCol_ScrollbarGrabActive] = scale_rgb(accent, 0.90f);

        c[ImGuiCol_PlotHistogram] = accent;
        c[ImGuiCol_NavHighlight] = accent;
        c[ImGuiCol_TextSelectedBg] = clamp_rgb(accent, 0.30f);
    } else {
        ImGui::StyleColorsLight(&style);
        const ImVec4 bg_win   = ImVec4(0.867f, 0.855f, 0.820f, 1.00f); // #DDDAD1 Warm Vellum (low-glare)
        const ImVec4 bg_panel = ImVec4(0.906f, 0.894f, 0.863f, 1.00f); // #E7E4DC (no pure white!)
        const ImVec4 bg_well  = ImVec4(0.831f, 0.816f, 0.773f, 1.00f); // #D4D0C5
        const ImVec4 border   = ImVec4(0.722f, 0.702f, 0.651f, 1.00f); // #B8B3A6
        const ImVec4 ink_acc  = scale_rgb(accent, 0.68f);

        c[ImGuiCol_Text] = ImVec4(0.102f, 0.098f, 0.090f, 1.00f);      // #1A1917
        c[ImGuiCol_TextDisabled] = muted_fg(false);
        c[ImGuiCol_WindowBg] = bg_win;
        c[ImGuiCol_ChildBg] = bg_panel;
        c[ImGuiCol_PopupBg] = ImVec4(0.918f, 0.906f, 0.875f, 0.99f);   // #EAE7DF
        c[ImGuiCol_Border] = border;
        c[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);

        c[ImGuiCol_FrameBg] = bg_well;
        c[ImGuiCol_FrameBgHovered] = mix_rgb(bg_well, accent, 0.14f);
        c[ImGuiCol_FrameBgActive] = mix_rgb(bg_well, accent, 0.24f);

        c[ImGuiCol_TitleBg] = bg_well;
        c[ImGuiCol_TitleBgActive] = bg_well;
        c[ImGuiCol_MenuBarBg] = bg_panel;

        c[ImGuiCol_Button] = ImVec4(0.863f, 0.847f, 0.808f, 1.00f);    // #DCD8CE
        c[ImGuiCol_ButtonHovered] = mix_rgb(ImVec4(0.812f, 0.792f, 0.753f, 1.0f), accent, 0.20f); // #CFCAC0 + amber
        c[ImGuiCol_ButtonActive] = mix_rgb(bg_panel, accent, 0.36f);

        c[ImGuiCol_CheckMark] = ink_acc;
        c[ImGuiCol_SliderGrab] = ink_acc;
        c[ImGuiCol_SliderGrabActive] = scale_rgb(accent, 0.56f);

        c[ImGuiCol_Tab] = bg_well;
        c[ImGuiCol_TabHovered] = mix_rgb(bg_panel, accent, 0.18f);
        c[ImGuiCol_TabSelected] = bg_panel;
        c[ImGuiCol_TabSelectedOverline] = ink_acc;
        c[ImGuiCol_TabDimmed] = bg_well;
        c[ImGuiCol_TabDimmedSelected] = bg_panel;
        c[ImGuiCol_TabDimmedSelectedOverline] = scale_rgb(accent, 0.60f);

        c[ImGuiCol_Header] = clamp_rgb(accent, 0.22f);
        c[ImGuiCol_HeaderHovered] = clamp_rgb(accent, 0.30f);
        c[ImGuiCol_HeaderActive] = clamp_rgb(accent, 0.42f);

        c[ImGuiCol_Separator] = border;
        c[ImGuiCol_SeparatorHovered] = ink_acc;
        c[ImGuiCol_SeparatorActive] = scale_rgb(accent, 0.56f);

        c[ImGuiCol_TableHeaderBg] = bg_well;
        c[ImGuiCol_TableBorderStrong] = border;
        c[ImGuiCol_TableBorderLight] = ImVec4(0.776f, 0.761f, 0.718f, 1.00f);
        c[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(0.08f, 0.07f, 0.05f, 0.032f);

        c[ImGuiCol_ScrollbarBg] = bg_well;
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.650f, 0.630f, 0.585f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered] = mix_rgb(ImVec4(0.58f, 0.56f, 0.51f, 1.0f), accent, 0.30f);
        c[ImGuiCol_ScrollbarGrabActive] = ink_acc;

        c[ImGuiCol_PlotHistogram] = ink_acc;
        c[ImGuiCol_NavHighlight] = ink_acc;
        c[ImGuiCol_TextSelectedBg] = clamp_rgb(accent, 0.28f);
    }
}

bool load_system_fonts(float base_px) {
    ImGuiIO& io = ImGui::GetIO();
    g_fonts = {};

    static constexpr const char* kRegular[] = {
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\arial.ttf",
    };
    static constexpr const char* kBold[] = {
        "C:\\Windows\\Fonts\\segoeuib.ttf",
        "C:\\Windows\\Fonts\\arialbd.ttf",
    };
    static constexpr const char* kMono[] = {
        "C:\\Windows\\Fonts\\consola.ttf",
        "C:\\Windows\\Fonts\\lucon.ttf",
    };

    g_fonts.regular = try_load_font(io, kRegular, 2, base_px);
    if (g_fonts.regular == nullptr) {
        g_fonts.regular = io.Fonts->AddFontDefault();
    }
    g_fonts.bold = try_load_font(io, kBold, 2, base_px + 2.0f);
    if (g_fonts.bold == nullptr) {
        g_fonts.bold = g_fonts.regular;
    }
    g_fonts.mono = try_load_font(io, kMono, 2, std::max(11.0f, base_px - 0.5f));
    if (g_fonts.mono == nullptr) {
        g_fonts.mono = g_fonts.regular;
    }
    g_fonts.display = try_load_font(io, kBold, 2, base_px + 10.0f);
    if (g_fonts.display == nullptr) {
        g_fonts.display = g_fonts.bold;
    }

    io.FontDefault = g_fonts.regular;
    return g_fonts.regular != nullptr && g_fonts.regular != io.Fonts->Fonts.front()
               ? true
               : (g_fonts.bold != g_fonts.regular);
}

void draw_badge(const char* text, ImVec4 color, bool dark) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImFont* font = g_fonts.regular ? g_fonts.regular : ImGui::GetFont();
    const float fsz = std::max(11.0f, font->FontSize - 2.0f);
    const ImVec2 tsz = font->CalcTextSizeA(fsz, 1000.0f, 0.0f, text);
    const ImVec2 pad(6.0f, 2.0f);
    const ImVec2 sz(tsz.x + pad.x * 2.0f, tsz.y + pad.y * 2.0f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(sz);

    const ImVec4 fg = accent_fg(color, dark);
    const ImVec4 bg = dark ? ImVec4(color.x, color.y, color.z, 0.16f)
                           : ImVec4(color.x, color.y, color.z, 0.13f);
    const ImVec4 bd = ImVec4(color.x, color.y, color.z, dark ? 0.55f : 0.48f);

    dl->AddRectFilled(pos, ImVec2(pos.x + sz.x, pos.y + sz.y), ImGui::ColorConvertFloat4ToU32(bg), 3.0f);
    dl->AddRect(pos, ImVec2(pos.x + sz.x, pos.y + sz.y), ImGui::ColorConvertFloat4ToU32(bd), 3.0f, 0, 1.0f);
    dl->AddText(font, fsz, ImVec2(pos.x + pad.x, pos.y + pad.y), ImGui::ColorConvertFloat4ToU32(fg), text);
}

void draw_card_accent_bar(ImVec2 rect_min, ImVec2 rect_max, ImVec4 accent, float width) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(
        ImVec2(rect_min.x, rect_min.y + 1.0f),
        ImVec2(rect_min.x + width, rect_max.y - 1.0f),
        ImGui::ColorConvertFloat4ToU32(accent),
        2.0f, ImDrawFlags_RoundCornersLeft);
}

bool draw_brand_header(const char* app_name,
                       const char* subtitle,
                       ImVec4 accent,
                       bool portable,
                       bool& dark_theme) {
    bool toggled = false;
    const float header_h = 40.0f;
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Reserve header band cleanly
    ImGui::BeginGroup();
    const float icon_sz = 28.0f;
    const ImVec2 ic_min(origin.x, origin.y + 4.0f);
    const ImVec2 ic_max(ic_min.x + icon_sz, ic_min.y + icon_sz);

    // Custom vector HazardBytes emblem: dark rounded square with 3 diagonal Hazard Amber stripes.
    const ImU32 ic_bg = IM_COL32(20, 22, 27, 255);
    const ImU32 ic_amber = ImGui::ColorConvertFloat4ToU32(kHazardAmber);
    const ImU32 ic_border = ImGui::ColorConvertFloat4ToU32(clamp_rgb(accent, 0.85f));
    dl->AddRectFilled(ic_min, ic_max, ic_bg, 4.0f);

    // Three clipped diagonal stripes across the square emblem (pure polygon math, crisp in SW renderer).
    dl->PushClipRect(ImVec2(ic_min.x + 2.0f, ic_min.y + 2.0f),
                     ImVec2(ic_max.x - 2.0f, ic_max.y - 2.0f), true);
    const float stripe_w = 4.2f;
    const float gap = 8.4f;
    for (int i = -1; i <= 2; ++i) {
        const float x0 = ic_min.x + static_cast<float>(i) * gap + 2.0f;
        const ImVec2 quad[4] = {
            ImVec2(x0, ic_max.y + 2.0f),
            ImVec2(x0 + stripe_w, ic_max.y + 2.0f),
            ImVec2(x0 + stripe_w + 15.0f, ic_min.y - 2.0f),
            ImVec2(x0 + 15.0f, ic_min.y - 2.0f),
        };
        dl->AddQuadFilled(quad[0], quad[1], quad[2], quad[3], ic_amber);
    }
    dl->PopClipRect();
    dl->AddRect(ic_min, ic_max, ic_border, 4.0f, 0, 1.2f);

    // Studio micro-tag stacked above bold app name + muted subtitle
    ImFont* reg = g_fonts.regular ? g_fonts.regular : ImGui::GetFont();
    ImFont* bold = g_fonts.bold ? g_fonts.bold : reg;
    const float text_x = ic_max.x + 10.0f;

    const float tag_sz = std::max(9.5f, reg->FontSize - 5.0f);
    dl->AddText(reg, tag_sz, ImVec2(text_x, origin.y + 1.0f),
                ImGui::ColorConvertFloat4ToU32(accent_fg(kHazardAmber, dark_theme)),
                "HAZARDBYTES");

    const ImVec2 name_pos(text_x, origin.y + 11.5f);
    const ImU32 name_col = ImGui::ColorConvertFloat4ToU32(ImGui::GetStyleColorVec4(ImGuiCol_Text));
    dl->AddText(bold, bold->FontSize, name_pos, name_col, app_name);
    const ImVec2 name_sz = bold->CalcTextSizeA(bold->FontSize, 1000.0f, 0.0f, app_name);

    if (subtitle != nullptr && *subtitle != '\0') {
        const float sub_x = name_pos.x + name_sz.x + 12.0f;
        const float sub_y = name_pos.y + (bold->FontSize - reg->FontSize) * 0.5f + 1.0f;
        dl->AddText(reg, reg->FontSize, ImVec2(sub_x, sub_y),
                    ImGui::ColorConvertFloat4ToU32(muted_fg(dark_theme)), subtitle);
    }

    // Right-aligned controls: optional PORTABLE badge + Light/Dark toggle button
    const char* toggle_lbl = dark_theme ? "Light" : "Dark";
    const float btn_w = std::max(54.0f, reg->CalcTextSizeA(reg->FontSize, 500.0f, 0.0f, toggle_lbl).x + 20.0f);
    const float btn_h = 24.0f;
    const float btn_x = origin.x + avail_w - btn_w;
    const float btn_y = origin.y + 6.0f;

    if (portable) {
        const char* p_txt = "PORTABLE";
        const float p_fsz = std::max(10.5f, reg->FontSize - 2.5f);
        const ImVec2 p_tsz = reg->CalcTextSizeA(p_fsz, 500.0f, 0.0f, p_txt);
        const float p_w = p_tsz.x + 14.0f;
        const float p_x = btn_x - p_w - 8.0f;
        const float p_y = origin.y + 7.5f;
        const ImVec2 p_max(p_x + p_w, p_y + 21.0f);
        const ImVec4 amber = kHazardAmber;
        dl->AddRectFilled(ImVec2(p_x, p_y), p_max,
                          ImGui::ColorConvertFloat4ToU32(ImVec4(amber.x, amber.y, amber.z, dark_theme ? 0.16f : 0.14f)), 3.0f);
        dl->AddRect(ImVec2(p_x, p_y), p_max,
                    ImGui::ColorConvertFloat4ToU32(ImVec4(amber.x, amber.y, amber.z, 0.62f)), 3.0f, 0, 1.0f);
        dl->AddText(reg, p_fsz, ImVec2(p_x + 7.0f, p_y + (21.0f - p_tsz.y) * 0.5f),
                    ImGui::ColorConvertFloat4ToU32(accent_fg(amber, dark_theme)), p_txt);
    }

    ImGui::SetCursorScreenPos(ImVec2(btn_x, btn_y));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 3.0f));
    if (ImGui::Button(toggle_lbl, ImVec2(btn_w, btn_h))) {
        dark_theme = !dark_theme;
        apply_theme(dark_theme, accent);
        toggled = true;
    }
    ImGui::PopStyleVar();

    // Crisp architectural bottom rule: subtle hairline across full width + 2px accent segment on left.
    const float rule_y = static_cast<float>(static_cast<int>(origin.y + header_h - 3.0f));
    const ImU32 line_col = ImGui::ColorConvertFloat4ToU32(ImGui::GetStyleColorVec4(ImGuiCol_Border));
    dl->AddRectFilled(ImVec2(origin.x, rule_y),
                      ImVec2(origin.x + avail_w, rule_y + 1.0f),
                      line_col);
    dl->AddRectFilled(ImVec2(origin.x, rule_y - 1.0f),
                      ImVec2(origin.x + std::min(avail_w, 180.0f), rule_y + 2.0f),
                      ImGui::ColorConvertFloat4ToU32(accent));

    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + header_h + 4.0f));
    ImGui::EndGroup();
    return toggled;
}

bool compact_button(const char* label) {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 3.0f));
    const bool pressed = ImGui::Button(label);
    ImGui::PopStyleVar();
    return pressed;
}

void same_line_wrap(float next_item_w, float spacing) {
    const float last_x = ImGui::GetItemRectMax().x;
    const float max_x = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    if (last_x + spacing + next_item_w <= max_x) {
        ImGui::SameLine(0.0f, spacing);
    }
}

void draw_shortcuts_modal(bool& open_flag,
                          const char* app_name,
                          const ShortcutEntry* items,
                          std::size_t count) {
    if (open_flag) {
        ImGui::OpenPopup("HBShortcutsModal");
        open_flag = false;
    }
    if (ImGui::BeginPopupModal("HBShortcutsModal", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (g_fonts.bold) ImGui::PushFont(g_fonts.bold);
        ImGui::Text("%s - Keyboard Shortcuts", app_name ? app_name : "HazardBytes");
        if (g_fonts.bold) ImGui::PopFont();
        ImGui::Separator();
        if (items && count > 0 && ImGui::BeginTable("HBShortcutsTbl", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthFixed, 135.0f);
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 320.0f);
            for (std::size_t i = 0; i < count; ++i) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                if (g_fonts.mono) ImGui::PushFont(g_fonts.mono);
                ImGui::TextColored(kHazardAmber, "%s", items[i].keys);
                if (g_fonts.mono) ImGui::PopFont();
                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(items[i].action);
            }
            ImGui::EndTable();
        }
        ImGui::Spacing();
        if (ImGui::Button("Close (Esc)", ImVec2(120.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

void handle_dpi_scale_change(SDL_Window* window, float /*base_px*/) {
    if (!window) return;
    static float s_last_scale = 1.0f;
    const float scale = std::clamp(SDL_GetWindowDisplayScale(window), 0.75f, 3.0f);
    if (std::fabs(scale - s_last_scale) > 0.02f) {
        s_last_scale = scale;
        ImGui::GetIO().FontGlobalScale = scale;
    }
}

} // namespace hb::ui
