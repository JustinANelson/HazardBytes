#include "hb/pad/pad.hpp"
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
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::size_t count_words(std::string_view s) {
    std::size_t count = 0;
    bool in_word = false;
    for (char ch : s) {
        const bool ws = std::isspace(static_cast<unsigned char>(ch)) != 0;
        if (!ws && !in_word) ++count;
        in_word = !ws;
    }
    return count;
}

struct ChecklistEntry {
    std::size_t line_index = 0;
    bool checked = false;
    std::string text;
};

std::vector<ChecklistEntry> parse_checklists(std::string_view content) {
    std::vector<ChecklistEntry> out;
    std::size_t pos = 0;
    std::size_t idx = 0;
    while (pos <= content.size()) {
        const std::size_t nl = content.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const std::size_t b0 = line.find("[ ]");
        const std::size_t b1 = line.find("[x]");
        const std::size_t b2 = line.find("[X]");
        const std::size_t hit = std::min({b0, b1, b2});
        if (hit != std::string_view::npos && hit + 3 <= line.size()) {
            std::string_view label = line.substr(hit + 3);
            while (!label.empty() && label.front() == ' ') label.remove_prefix(1);
            out.push_back(ChecklistEntry{idx, hit != b0, std::string(label)});
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
        ++idx;
    }
    return out;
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

    const auto data_dir = hb::resolve_config_dir("Pad", portable);
    hb::pad::ensure_default_snippets(data_dir);
    auto notes = hb::pad::list_files(data_dir / "notes", ".md");
    auto snippets = hb::pad::list_files(data_dir / "snippets", ".txt");

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    std::string title = std::string("HazardBytes Pad v") + hb::kVersion + (portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), 1080, 680, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 860, 560);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software") : nullptr;
    if (!renderer && window) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) { SDL_Quit(); return 1; }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    bool dark = true;
    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(dark, hb::ui::kAccentPad);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    std::filesystem::path active_path;
    std::vector<char> editor_buf(64 * 1024, '\0');
    char search_buf[128]{};
    char new_name_buf[128]{};
    std::string cached_search;
    std::vector<hb::pad::SearchHit> content_hits;
    bool dirty = false;
    double dirty_since = 0.0;
    bool show_checklists = false;
    bool pin_on_top = false;
    std::string toast;

    auto set_editor_text = [&](const std::string& body) {
        std::fill(editor_buf.begin(), editor_buf.end(), '\0');
        const std::size_t n = std::min(body.size(), editor_buf.size() - 1);
        std::copy_n(body.data(), n, editor_buf.data());
    };

    auto save_active = [&](bool silent = false) {
        if (active_path.empty()) return;
        if (hb::pad::save_text_file(active_path, editor_buf.data())) {
            dirty = false;
            if (!silent) toast = "Saved " + active_path.filename().string() + " (atomic).";
            else toast = "Auto-saved " + active_path.filename().string() + ".";
        } else if (!silent) {
            toast = "Save failed: " + active_path.filename().string();
        }
    };

    auto open_note = [&](const std::filesystem::path& p) {
        if (dirty && !active_path.empty() && !demo_verify) save_active(true);
        active_path = p;
        set_editor_text(hb::pad::load_text_file(p));
        dirty = false;
    };

    if (!notes.empty()) open_note(notes.front().path);
    if (demo_verify) {
        const char* demo_text =
            "# Building B - Site Walk Notes\n\n"
            "Date: 2026-12-28\n"
            "Sheet Ref: A1.01 / S2.01\n\n"
            "## Open Items\n"
            "- [ ] Confirm footing F1 depth (24\" W x 12\" D) per RFI-04\n"
            "- [ ] Verify rebar lap splice length before pour\n"
            "- [x] Captured field photos & stripped GPS metadata with hb_convert\n";
        set_editor_text(demo_text);
        dirty = false;
        show_checklists = true;
        toast = "Auto-save, global search, checklists & Pin Top enabled (plain UTF-8 .md).";
    }

    bool running = true, needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 6, frame_counter = 0;

    while (running) {
        SDL_Event ev;
        if (screenshot_path.empty() ? SDL_WaitEventTimeout(&ev, (dirty || idle_frames > 0) ? 16 : 250) : SDL_PollEvent(&ev)) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window))) {
                    running = false;
                } else if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST && dirty && !demo_verify) {
                    save_active(true);
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        if (dirty && !demo_verify && (ImGui::GetTime() - dirty_since >= 1.5)) {
            save_active(true);
            needs_redraw = true;
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S) && !active_path.empty()) {
            save_active(false);
        }

        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        if (cached_search != search_buf) {
            cached_search = search_buf;
            content_hits = cached_search.empty() ? std::vector<hb::pad::SearchHit>{}
                                                 : hb::pad::search_all_notes(notes, cached_search, 32);
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("PadRoot", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Offline Markdown Notes & Snippets";
            hb::ui::draw_brand_header("Pad", sub.c_str(), hb::ui::kAccentPad, portable, dark);
        }

        const float body_h = std::max(120.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 6.0f);
        ImGui::BeginChild("PadSide", ImVec2(270.0f, body_h), true);
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##search", "Search all notes...", search_buf, sizeof(search_buf));
        ImGui::SetNextItemWidth(-62.0f);
        ImGui::InputTextWithHint("##newname", "New note...", new_name_buf, sizeof(new_name_buf));
        ImGui::SameLine();
        if (ImGui::Button("New")) {
            std::string nm = new_name_buf[0] != '\0' ? new_name_buf : ("Note_" + std::to_string(notes.size() + 1));
            const auto np = data_dir / "notes" / (nm + ".md");
            hb::pad::save_text_file(np, "# " + nm + "\n\n");
            notes = hb::pad::list_files(data_dir / "notes", ".md");
            open_note(np);
            new_name_buf[0] = '\0';
        }
        ImGui::Separator();
        ImGui::TextDisabled("Notes");
        for (const auto& n : hb::pad::filter_notes(notes, search_buf)) {
            if (ImGui::Selectable(n.name.c_str(), n.path == active_path)) open_note(n.path);
        }
        if (!content_hits.empty()) {
            ImGui::Separator();
            ImGui::TextDisabled("Content Matches (%zu)", content_hits.size());
            for (int hi = 0; hi < static_cast<int>(content_hits.size()); ++hi) {
                const auto& h = content_hits[hi];
                ImGui::PushID(5000 + hi);
                char lbl[160];
                std::snprintf(lbl, sizeof(lbl), "%s:%d  %s", h.note_name.c_str(), h.line_number, h.line_preview.c_str());
                if (ImGui::Selectable(lbl, false)) open_note(h.path);
                ImGui::PopID();
            }
        }
        ImGui::Separator();
        ImGui::TextDisabled("Reusable Snippets");
        for (const auto& s : snippets) {
            ImGui::PushID(s.name.c_str());
            if (ImGui::SmallButton("Copy")) {
                ImGui::SetClipboardText(hb::pad::load_text_file(s.path).c_str());
                toast = "Copied snippet: " + s.name;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Ins")) {
                const std::string body = hb::pad::load_text_file(s.path);
                const std::size_t cur = std::strlen(editor_buf.data());
                if (cur + body.size() + 2 < editor_buf.size()) {
                    if (cur > 0) editor_buf[cur] = '\n';
                    std::copy_n(body.data(), body.size(), editor_buf.data() + (cur > 0 ? cur + 1 : cur));
                    dirty = true;
                    dirty_since = ImGui::GetTime();
                }
            }
            ImGui::SameLine();
            ImGui::TextUnformatted(s.name.c_str());
            ImGui::PopID();
        }
        ImGui::EndChild();

        ImGui::SameLine();
        ImGui::BeginChild("PadEditor", ImVec2(0, body_h), true);
        if (ImGui::Button(dirty ? "Save (Ctrl+S) *" : "Save (Ctrl+S)") && !active_path.empty()) {
            save_active(false);
        }
        hb::ui::same_line_wrap(80.0f, 6.0f);
        if (ImGui::Button("Copy All")) {
            ImGui::SetClipboardText(editor_buf.data());
            toast = "Copied note to clipboard.";
        }
        hb::ui::same_line_wrap(98.0f, 6.0f);
        if (ImGui::Button("Open Folder")) hb::ui::open_path(data_dir);
        hb::ui::same_line_wrap(92.0f, 6.0f);
        if (show_checklists) {
            ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
        }
        if (ImGui::Button("Checklists")) show_checklists = !show_checklists;
        if (show_checklists) ImGui::PopStyleColor(2);
        hb::ui::same_line_wrap(74.0f, 6.0f);
        if (pin_on_top) {
            ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
        }
        if (ImGui::Button("Pin Top")) {
            pin_on_top = !pin_on_top;
            SDL_SetWindowAlwaysOnTop(window, pin_on_top);
        }
        if (pin_on_top) ImGui::PopStyleColor(2);
        hb::ui::same_line_wrap(120.0f, 10.0f);
        ImGui::TextDisabled("%s", active_path.filename().string().c_str());

        if (show_checklists) {
            const auto checks = parse_checklists(editor_buf.data());
            if (!checks.empty()) {
                const float chk_row_h = ImGui::GetFrameHeightWithSpacing();
                const float chk_h = std::min(190.0f, chk_row_h * static_cast<float>(checks.size()) + 18.0f);
                ImGui::BeginChild("ChecklistBar", ImVec2(0.0f, chk_h), true);
                for (std::size_t ci = 0; ci < checks.size(); ++ci) {
                    bool val = checks[ci].checked;
                    ImGui::PushID(static_cast<int>(ci));
                    if (ImGui::Checkbox(checks[ci].text.c_str(), &val)) {
                        set_editor_text(hb::pad::toggle_checklist_line(editor_buf.data(), checks[ci].line_index));
                        dirty = true;
                        dirty_since = ImGui::GetTime();
                    }
                    ImGui::PopID();
                }
                ImGui::EndChild();
            }
        }

        if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
        if (ImGui::InputTextMultiline("##editor", editor_buf.data(), editor_buf.size(),
                                      ImVec2(-1.0f, -1.0f))) {
            dirty = true;
            dirty_since = ImGui::GetTime();
        }
        if (hb::ui::fonts().mono) ImGui::PopFont();
        ImGui::EndChild();

        ImGui::Separator();
        const std::string_view sv(editor_buf.data());
        ImGui::TextDisabled("%zu words · %zu chars  |  ", count_words(sv), sv.size());
        ImGui::SameLine();
        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "%s",
                           toast.empty() ? data_dir.string().c_str() : toast.c_str());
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

    if (dirty && !active_path.empty() && !demo_verify) save_active(true);

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
