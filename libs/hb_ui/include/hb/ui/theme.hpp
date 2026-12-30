#pragma once

#include "imgui.h"

#include <cstddef>

struct SDL_Window;

namespace hb::ui {

struct ShortcutEntry {
    const char* keys;
    const char* action;
};

struct ThemeFonts {
    ImFont* regular = nullptr;
    ImFont* bold = nullptr;
    ImFont* mono = nullptr;
    ImFont* display = nullptr;
};

// Unified signature accent for the HazardBytes "Machined Carbon" / "Warm Vellum" suite.
inline constexpr ImVec4 kHazardAmber   = ImVec4(0.961f, 0.651f, 0.137f, 1.00f); // #F5A623
inline constexpr ImVec4 kAccentToolbox = kHazardAmber;
inline constexpr ImVec4 kAccentSweep   = kHazardAmber;
inline constexpr ImVec4 kAccentPdf     = kHazardAmber;
inline constexpr ImVec4 kAccentConvert = kHazardAmber;
inline constexpr ImVec4 kAccentCapture = kHazardAmber;
inline constexpr ImVec4 kAccentView    = kHazardAmber;
inline constexpr ImVec4 kAccentPad     = kHazardAmber;
inline constexpr ImVec4 kAccentNet     = kHazardAmber;
inline constexpr ImVec4 kAccentDeck    = kHazardAmber;
inline constexpr ImVec4 kAccentLog     = kHazardAmber;
inline constexpr ImVec4 kAccentSerial  = kHazardAmber;

void apply_theme(bool dark, ImVec4 accent = kAccentToolbox);
bool load_system_fonts(float base_px = 15.0f);
inline bool load_system_font(float size_px) { return load_system_fonts(size_px); }
const ThemeFonts& fonts();

// Returns a high-contrast foreground color derived from an accent for Light/Dark readability.
ImVec4 accent_fg(ImVec4 accent, bool dark);
// Returns muted secondary text color matching the current theme.
ImVec4 muted_fg(bool dark);
// Returns status colors tuned for Industrial Graphite / Drafting Paper contrast.
ImVec4 ok_fg(bool dark);
ImVec4 warn_fg(bool dark);
ImVec4 err_fg(bool dark);
// Matches SDL_SetRenderDrawColor clear color to ImGuiCol_WindowBg.
void get_clear_rgb(bool dark, unsigned char& r, unsigned char& g, unsigned char& b);

// Draws the 40px vector HazardBytes brand header bar with diagonal warning-stripe emblem,
// studio tag, bold app name, subtitle, optional PORTABLE badge, Light/Dark toggle, and
// architectural bottom accent rule. Returns true if the user toggled Dark/Light mode.
bool draw_brand_header(const char* app_name,
                       const char* subtitle,
                       ImVec4 accent,
                       bool portable,
                       bool& dark_theme);

// Draws a crisp small bordered pill badge (e.g. status label) with subtle tinted fill.
void draw_badge(const char* text, ImVec4 color, bool dark);

// Draws a small left-side vertical accent bar on the last child window (e.g. cards).
void draw_card_accent_bar(ImVec2 rect_min, ImVec2 rect_max, ImVec4 accent, float width = 3.0f);

// Places the next item on the same line if it fits within the current content region,
// otherwise wraps cleanly onto the next line to prevent right-edge clipping.
void same_line_wrap(float next_item_w, float spacing = 6.0f);

// Compact button for dense toolbars and table rows. Use instead of ImGui::SmallButton, whose
// zero vertical padding clips descenders against the frame.
bool compact_button(const char* label);

// Opens/renders a lightweight global keyboard shortcut sheet modal (triggered via F1).
void draw_shortcuts_modal(bool& open_flag,
                          const char* app_name,
                          const ShortcutEntry* items,
                          std::size_t count);

// Tracks SDL display scale changes across monitors and updates ImGui font scale cleanly.
void handle_dpi_scale_change(SDL_Window* window, float base_px = 15.0f);

} // namespace hb::ui
