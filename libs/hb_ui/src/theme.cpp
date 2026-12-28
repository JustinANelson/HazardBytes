#include "hb/ui/theme.hpp"

#include "imgui.h"

#include <filesystem>

namespace hb::ui {

void apply_theme(bool dark) {
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0.0f;
    style.ChildRounding = 4.0f;
    style.FrameRounding = 4.0f;
    style.PopupRounding = 4.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 4.0f;
    style.TabRounding = 4.0f;

    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;

    style.WindowPadding = ImVec2(10.0f, 8.0f);
    style.FramePadding = ImVec2(8.0f, 5.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.CellPadding = ImVec2(6.0f, 4.0f);
    style.ScrollbarSize = 12.0f;

    ImVec4* c = style.Colors;
    if (dark) {
        ImGui::StyleColorsDark(&style);
        c[ImGuiCol_Text] = ImVec4(0.89f, 0.92f, 0.96f, 1.00f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.50f, 0.56f, 0.64f, 1.00f);
        c[ImGuiCol_WindowBg] = ImVec4(0.075f, 0.094f, 0.118f, 1.00f);
        c[ImGuiCol_ChildBg] = ImVec4(0.098f, 0.122f, 0.153f, 1.00f);
        c[ImGuiCol_PopupBg] = ImVec4(0.10f, 0.125f, 0.16f, 0.98f);
        c[ImGuiCol_Border] = ImVec4(0.18f, 0.22f, 0.28f, 1.00f);
        c[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);

        c[ImGuiCol_FrameBg] = ImVec4(0.06f, 0.078f, 0.102f, 1.00f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.14f, 0.18f, 0.23f, 1.00f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.17f, 0.22f, 0.29f, 1.00f);

        c[ImGuiCol_TitleBg] = ImVec4(0.055f, 0.07f, 0.09f, 1.00f);
        c[ImGuiCol_TitleBgActive] = ImVec4(0.055f, 0.07f, 0.09f, 1.00f);
        c[ImGuiCol_MenuBarBg] = ImVec4(0.085f, 0.105f, 0.135f, 1.00f);

        c[ImGuiCol_Button] = ImVec4(0.14f, 0.18f, 0.235f, 1.00f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.20f, 0.26f, 0.34f, 1.00f);
        c[ImGuiCol_ButtonActive] = ImVec4(0.24f, 0.44f, 0.72f, 1.00f);

        c[ImGuiCol_Header] = ImVec4(0.18f, 0.38f, 0.64f, 0.45f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.22f, 0.46f, 0.78f, 0.55f);
        c[ImGuiCol_HeaderActive] = ImVec4(0.24f, 0.52f, 0.88f, 0.70f);

        c[ImGuiCol_Separator] = ImVec4(0.20f, 0.25f, 0.32f, 1.00f);
        c[ImGuiCol_SeparatorHovered] = ImVec4(0.28f, 0.56f, 0.92f, 0.85f);
        c[ImGuiCol_SeparatorActive] = ImVec4(0.32f, 0.62f, 0.98f, 1.00f);

        c[ImGuiCol_TableHeaderBg] = ImVec4(0.08f, 0.10f, 0.13f, 1.00f);
        c[ImGuiCol_TableBorderStrong] = ImVec4(0.18f, 0.22f, 0.28f, 1.00f);
        c[ImGuiCol_TableBorderLight] = ImVec4(0.13f, 0.16f, 0.20f, 1.00f);
        c[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(1.00f, 1.00f, 1.00f, 0.025f);

        c[ImGuiCol_ScrollbarBg] = ImVec4(0.06f, 0.075f, 0.098f, 1.00f);
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.22f, 0.27f, 0.34f, 1.00f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.30f, 0.37f, 0.46f, 1.00f);
        c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.36f, 0.45f, 0.56f, 1.00f);
        c[ImGuiCol_PlotHistogram] = ImVec4(0.23f, 0.51f, 0.96f, 1.00f);
        c[ImGuiCol_NavHighlight] = ImVec4(0.28f, 0.58f, 0.96f, 1.00f);
    } else {
        ImGui::StyleColorsLight(&style);
        c[ImGuiCol_Text] = ImVec4(0.10f, 0.12f, 0.15f, 1.00f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.42f, 0.46f, 0.52f, 1.00f);
        c[ImGuiCol_WindowBg] = ImVec4(0.945f, 0.953f, 0.965f, 1.00f);
        c[ImGuiCol_ChildBg] = ImVec4(1.00f, 1.00f, 1.00f, 1.00f);
        c[ImGuiCol_PopupBg] = ImVec4(1.00f, 1.00f, 1.00f, 0.98f);
        c[ImGuiCol_Border] = ImVec4(0.78f, 0.81f, 0.86f, 1.00f);

        c[ImGuiCol_FrameBg] = ImVec4(0.99f, 0.99f, 1.00f, 1.00f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.91f, 0.94f, 0.98f, 1.00f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.84f, 0.90f, 0.97f, 1.00f);

        c[ImGuiCol_Button] = ImVec4(0.91f, 0.93f, 0.96f, 1.00f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.84f, 0.89f, 0.96f, 1.00f);
        c[ImGuiCol_ButtonActive] = ImVec4(0.72f, 0.82f, 0.96f, 1.00f);

        c[ImGuiCol_Header] = ImVec4(0.18f, 0.45f, 0.84f, 0.20f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.18f, 0.45f, 0.84f, 0.30f);
        c[ImGuiCol_HeaderActive] = ImVec4(0.18f, 0.45f, 0.84f, 0.42f);

        c[ImGuiCol_Separator] = ImVec4(0.76f, 0.79f, 0.84f, 1.00f);
        c[ImGuiCol_SeparatorHovered] = ImVec4(0.18f, 0.45f, 0.84f, 0.75f);
        c[ImGuiCol_SeparatorActive] = ImVec4(0.14f, 0.40f, 0.80f, 1.00f);

        c[ImGuiCol_TableHeaderBg] = ImVec4(0.93f, 0.94f, 0.96f, 1.00f);
        c[ImGuiCol_TableBorderStrong] = ImVec4(0.78f, 0.81f, 0.86f, 1.00f);
        c[ImGuiCol_TableBorderLight] = ImVec4(0.88f, 0.90f, 0.93f, 1.00f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(0.00f, 0.00f, 0.00f, 0.025f);
        c[ImGuiCol_PlotHistogram] = ImVec4(0.18f, 0.45f, 0.86f, 1.00f);
    }
}

bool load_system_font(float size_px) {
    ImGuiIO& io = ImGui::GetIO();
#ifdef _WIN32
    constexpr const char* kCandidates[] = {
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\arial.ttf",
    };
    for (const char* path : kCandidates) {
        std::error_code ec;
        if (std::filesystem::exists(path, ec) && !ec) {
            ImFont* font = io.Fonts->AddFontFromFileTTF(path, size_px);
            if (font != nullptr) {
                return true;
            }
        }
    }
#endif
    (void)size_px;
    io.Fonts->AddFontDefault();
    return false;
}

} // namespace hb::ui
