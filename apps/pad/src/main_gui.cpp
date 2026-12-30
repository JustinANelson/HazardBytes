#include "hb/pad/pad.hpp"
#include "hb/files.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
#include "hb/ui/platform.hpp"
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
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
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

std::string make_timestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &now);
#else
    localtime_r(&now, &tm_buf);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M ", &tm_buf);
    return buf;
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

std::size_t replace_all_case_sensitive(std::string& text, std::string_view needle, std::string_view repl) {
    if (needle.empty()) return 0;
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        text.replace(pos, needle.size(), repl);
        pos += repl.size();
        ++count;
    }
    return count;
}

struct EditorCbState {
    int cursor_pos = 0;
    std::vector<char>* text = nullptr;
    std::string insert; // put in at the cursor by the editor itself, which ignores outside changes while in use
};

struct PendingSavePick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_html_save_picked(void* userdata, const char* const* filelist, int /*filter*/) {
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

int editor_cursor_cb(ImGuiInputTextCallbackData* data) {
    auto* st = static_cast<EditorCbState*>(data->UserData);
    if (st && data->EventFlag == ImGuiInputTextFlags_CallbackResize) { // notes can be any length
        st->text->resize(static_cast<std::size_t>(data->BufSize) + st->text->size() / 2);
        data->Buf = st->text->data();
        return 0;
    }
    if (st && data->EventFlag == ImGuiInputTextFlags_CallbackAlways && !st->insert.empty()) {
        data->InsertChars(data->CursorPos, st->insert.c_str());
        st->insert.clear();
    }
    if (st) st->cursor_pos = data->CursorPos;
    if (data->EventFlag == ImGuiInputTextFlags_CallbackCompletion) {
        data->InsertChars(data->CursorPos, "  ");
    }
    return 0;
}

std::string draw_markdown_preview(std::string_view content, bool dark) {
    std::string clicked_link;
    bool in_code = false;
    const ImVec4 amber = hb::ui::accent_fg(hb::ui::kHazardAmber, dark);
    const ImVec4 muted = hb::ui::muted_fg(dark);
    const ImVec4 ok = hb::ui::ok_fg(dark);
    std::size_t pos = 0;

    while (pos <= content.size()) {
        const std::size_t nl = content.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

        if (line.rfind("```", 0) == 0) {
            in_code = !in_code;
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
            continue;
        }

        if (in_code) {
            if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
            ImGui::TextColored(amber, "  %.*s", static_cast<int>(line.size()), line.data());
            if (hb::ui::fonts().mono) ImGui::PopFont();
        } else if (line.empty()) {
            ImGui::Spacing();
        } else if (line.rfind("### ", 0) == 0) {
            std::string_view t = line.substr(4);
            if (hb::ui::fonts().bold) ImGui::PushFont(hb::ui::fonts().bold);
            ImGui::TextColored(amber, "%.*s", static_cast<int>(t.size()), t.data());
            if (hb::ui::fonts().bold) ImGui::PopFont();
        } else if (line.rfind("## ", 0) == 0) {
            std::string_view t = line.substr(3);
            if (hb::ui::fonts().bold) ImGui::PushFont(hb::ui::fonts().bold);
            ImGui::TextUnformatted(t.data(), t.data() + t.size());
            if (hb::ui::fonts().bold) ImGui::PopFont();
            ImGui::Separator();
        } else if (line.rfind("# ", 0) == 0) {
            std::string_view t = line.substr(2);
            if (hb::ui::fonts().display) ImGui::PushFont(hb::ui::fonts().display);
            else if (hb::ui::fonts().bold) ImGui::PushFont(hb::ui::fonts().bold);
            ImGui::TextColored(amber, "%.*s", static_cast<int>(t.size()), t.data());
            if (hb::ui::fonts().display || hb::ui::fonts().bold) ImGui::PopFont();
            ImGui::Separator();
        } else if (line.rfind("- [x] ", 0) == 0 || line.rfind("- [X] ", 0) == 0 ||
                   line.rfind("* [x] ", 0) == 0 || line.rfind("* [X] ", 0) == 0) {
            std::string_view t = line.substr(6);
            ImGui::TextColored(ok, "[x]");
            ImGui::SameLine();
            ImGui::TextColored(muted, "%.*s", static_cast<int>(t.size()), t.data());
        } else if (line.rfind("- [ ] ", 0) == 0 || line.rfind("* [ ] ", 0) == 0) {
            std::string_view t = line.substr(6);
            ImGui::TextColored(amber, "[ ]");
            ImGui::SameLine();
            ImGui::TextWrapped("%.*s", static_cast<int>(t.size()), t.data());
        } else if (line.rfind("- ", 0) == 0 || line.rfind("* ", 0) == 0) {
            std::string_view t = line.substr(2);
            ImGui::Bullet();
            ImGui::SameLine();
            ImGui::TextWrapped("%.*s", static_cast<int>(t.size()), t.data());
        } else if (line.rfind("> ", 0) == 0) {
            std::string_view t = line.substr(2);
            ImGui::TextColored(muted, "| %.*s", static_cast<int>(t.size()), t.data());
        } else {
            ImGui::TextWrapped("%.*s", static_cast<int>(line.size()), line.data());
        }

        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }

    const auto links = hb::pad::extract_wiki_links(content);
    if (!links.empty()) {
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextDisabled("Linked Notes:");
        for (const auto& lk : links) {
            ImGui::SameLine(0.0f, 6.0f);
            const std::string lbl = "[[" + lk + "]]";
            if (hb::ui::compact_button(lbl.c_str())) clicked_link = lk;
        }
    }
    return clicked_link;
}

std::vector<std::string> collect_all_tags(const std::vector<hb::pad::NoteMeta>& notes,
                                          const std::filesystem::path& active_path,
                                          std::string_view active_text) {
    std::vector<std::string> tags;
    std::unordered_set<std::string> seen;
    auto add_from = [&](std::string_view text) {
        for (const auto& t : hb::pad::extract_tags(text)) {
            if (seen.insert(t).second) tags.push_back(t);
        }
    };
    add_from(active_text);
    for (const auto& n : notes) {
        if (n.path == active_path) continue;
        add_from(hb::pad::load_text_file(n.path));
    }
    std::sort(tags.begin(), tags.end());
    if (tags.size() > 16) tags.resize(16);
    return tags;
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
    const auto data_dir = hb::resolve_config_dir("Pad", portable);
    const auto prefs_path = data_dir / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    bool dark = prefs.get_bool("dark_theme", true);
    bool show_preview = prefs.get_bool("show_preview", false);
    const int init_w = std::clamp(prefs.get_int("win_w", 1120), 860, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 700), 560, 1600);

    std::string screenshot_path;
    bool demo_verify = false;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i]) continue;
        const std::string_view a(argv[i]);
        if (a == "--demo-verify") demo_verify = true;
        else if (a == "--light") dark = false;
        else if (a == "--screenshot" && i + 1 < argc) screenshot_path = argv[++i];
    }

    hb::pad::ensure_default_snippets(data_dir);
    auto notes = hb::pad::list_files(data_dir / "notes", ".md");
    auto snippets = hb::pad::list_files(data_dir / "snippets", ".txt");

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return 1;
    std::string title = std::string("HazardBytes Pad v") + hb::kVersion + (portable ? " [Portable]" : "");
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
    hb::ui::apply_theme(dark, hb::ui::kAccentPad);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    PendingSavePick html_pick{.wake_event = wake_evt};

    std::filesystem::path active_path;
    std::filesystem::file_time_type active_disk_mtime{};
    bool has_disk_mtime = false;
    bool external_modified = false;
    std::vector<char> editor_buf(64 * 1024, '\0');
    EditorCbState editor_cb{.text = &editor_buf};
    bool editor_active = false;
    char search_buf[128]{};
    char new_name_buf[128]{};
    char find_buf[128]{};
    char repl_buf[128]{};
    char rename_buf[128]{};
    char switcher_buf[128]{};
    bool open_switcher = false;
    std::filesystem::path ctx_target_path;
    bool open_rename_modal = false;
    bool show_find_replace = false;
    bool show_checklists = false;
    bool pin_on_top = false;
    bool open_shortcuts = false;
    std::string cached_search;
    std::vector<hb::pad::SearchHit> content_hits;
    std::vector<std::string> cached_tags;
    bool tags_dirty = true;
    bool dirty = false;
    double dirty_since = 0.0;
    std::string toast;

    auto set_editor_text = [&](const std::string& body) {
        editor_buf.assign(std::max<std::size_t>(64 * 1024, body.size() + body.size() / 2 + 1), '\0');
        std::copy(body.begin(), body.end(), editor_buf.begin());
        tags_dirty = true;
    };

    auto insert_at_cursor = [&](std::string_view text) {
        if (editor_active) {
            editor_cb.insert += text;
            return;
        }
        std::string cur(editor_buf.data());
        const std::size_t pos = std::min<std::size_t>(
            editor_cb.cursor_pos >= 0 ? static_cast<std::size_t>(editor_cb.cursor_pos) : cur.size(),
            cur.size());
        cur.insert(pos, text);
        set_editor_text(cur);
        editor_cb.cursor_pos = static_cast<int>(pos + text.size());
        dirty = true;
        dirty_since = ImGui::GetTime();
    };

    auto changed_on_disk = [&]() {
        std::error_code ec;
        const auto now = std::filesystem::last_write_time(active_path, ec);
        return has_disk_mtime && !ec && now != active_disk_mtime;
    };

    auto save_active = [&](bool silent = false) {
        if (active_path.empty()) return false;
        if (external_modified || changed_on_disk()) { // the person decides which version stays
            external_modified = true;
            toast = "Not saved: another program changed this note. Choose Reload or Keep Mine.";
            return false;
        }
        const std::string name = hb::path_utf8(active_path.filename());
        if (!hb::pad::save_text_file(active_path, editor_buf.data())) {
            toast = "Could not save " + name + "! Trying again every few seconds.";
            dirty_since = ImGui::GetTime() + 5.0;
            return false;
        }
        dirty = false;
        std::error_code ec;
        active_disk_mtime = std::filesystem::last_write_time(active_path, ec);
        has_disk_mtime = !ec;
        toast = silent ? ("Auto-saved " + name + ".") : ("Saved " + name + " (atomic).");
        return true;
    };

    // Before the text in the editor is replaced or the app closes: true once nothing typed can get lost.
    auto put_away = [&]() {
        if (!dirty || active_path.empty() || demo_verify || save_active(true)) return true;
        const auto copy = hb::pad::save_aside(active_path, editor_buf.data());
        if (copy.empty()) {
            toast = "Your changes could not be saved, so this note stays open. Copy All still works.";
            return false;
        }
        dirty = false;
        notes = hb::pad::list_files(data_dir / "notes", ".md");
        toast = "Your version was saved as " + hb::path_utf8(copy.filename()) + ".";
        return true;
    };

    auto open_note = [&](const std::filesystem::path& p) {
        const auto file = p; // `p` may belong to the list that put_away() renews
        if (!put_away()) return;
        std::string body, why;
        if (!hb::pad::read_text_file(file, body, &why)) {
            toast = "Cannot open " + hb::path_utf8(file.filename()) + ": " + why + ".";
            return;
        }
        if (file != active_path) editor_cb.cursor_pos = -1; // text is inserted at the end until a place is chosen
        editor_cb.insert.clear();                           // was meant for the note before
        active_path = file;
        set_editor_text(body);
        std::error_code ec;
        active_disk_mtime = std::filesystem::last_write_time(file, ec);
        has_disk_mtime = !ec;
        external_modified = false;
        dirty = false;
    };

    // Opens the note if there is one by that name, however it is capitalized.
    auto open_or_create_note_by_name = [&](const std::string& nm) {
        if (nm.empty()) return;
        const auto np = hb::pad::note_path(data_dir / "notes", nm);
        std::error_code ec;
        if (!std::filesystem::exists(np, ec) && !hb::pad::save_text_file(np, "# " + nm + "\n\n")) {
            toast = "Could not create " + hb::path_utf8(np.filename()) + ".";
            return;
        }
        notes = hb::pad::list_files(data_dir / "notes", ".md");
        open_note(np);
    };

    if (!notes.empty()) open_note(notes.front().path);
    if (demo_verify) {
        const char* demo_text =
            "# Building B - Site Walk Notes\n\n"
            "Date: 2026-12-29\n"
            "Sheet Ref: A1.01 / S2.01  |  See [[RFI Log]]\n"
            "Tags: #site-walk #rfi #concrete\n\n"
            "## Open Items\n"
            "- [ ] Confirm footing F1 depth (24\" W x 12\" D) per RFI-04\n"
            "- [ ] Verify rebar lap splice length before pour\n"
            "- [x] Captured field photos & stripped GPS metadata\n\n"
            "### Field Spec Note\n"
            "```text\n"
            "Concrete: 4000 psi @ 28 days, 4\" slump\n"
            "```\n";
        set_editor_text(demo_text);
        dirty = false;
        show_checklists = false;
        show_preview = true;
        show_find_replace = false;
        toast = "Split preview, #tags, Ctrl+H replace, F5 timestamp & right-click rename/delete.";
    }

    static constexpr hb::ui::ShortcutEntry kShortcuts[] = {
        {"Ctrl+S", "Save active note atomically"},
        {"Ctrl+P", "Quick Switcher (jump/create note)"},
        {"Ctrl+H", "Toggle Find & Replace bar"},
        {"Tab", "Insert 2-space indent"},
        {"F5", "Insert timestamp (YYYY-MM-DD HH:MM)"},
        {"F1", "Show keyboard shortcuts"},
    };

    bool close_refused = false;
    bool running = true, needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 6, frame_counter = 0;

    while (running) {
        SDL_Event ev;
        const bool want_poll = !screenshot_path.empty();
        const bool wait_short = dirty || idle_frames > 0;
        const bool got_ev = want_poll ? SDL_PollEvent(&ev)
                                      : (wait_short ? SDL_WaitEventTimeout(&ev, 16) : SDL_WaitEvent(&ev));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window))) {
                    if (put_away() || close_refused) running = false;
                    else {
                        close_refused = true;
                        toast = "Your changes could not be saved. Copy them with Copy All, or close again to lose them.";
                    }
                } else if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST && dirty && !demo_verify && !external_modified) {
                    save_active(true);
                } else if (ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED && !active_path.empty() && has_disk_mtime && !demo_verify) {
                    if (changed_on_disk()) external_modified = true;
                } else if (ev.type == SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED ||
                           ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        if (dirty && !demo_verify && !external_modified && (ImGui::GetTime() - dirty_since >= 1.5)) {
            save_active(true);
            needs_redraw = true;
        }
        {
            std::lock_guard<std::mutex> lock(html_pick.mutex);
            if (html_pick.has_value) {
                const std::string hp = std::move(html_pick.path);
                html_pick.has_value = false;
                toast = hb::pad::export_markdown_html(hb::path_utf8(active_path.stem()), editor_buf.data(), hp)
                            ? ("Exported HTML: " + hp)
                            : "HTML export failed.";
                needs_redraw = true;
            }
        }

        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        if (cached_search != search_buf) {
            cached_search = search_buf;
            content_hits = cached_search.empty() ? std::vector<hb::pad::SearchHit>{}
                                                 : hb::pad::search_all_notes(notes, cached_search, 32);
        }
        if (tags_dirty) {
            cached_tags = collect_all_tags(notes, active_path, editor_buf.data());
            tags_dirty = false;
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_S) && !active_path.empty()) {
            save_active(false);
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_H)) {
            show_find_replace = !show_find_replace;
        }
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_P)) {
            open_switcher = true;
            switcher_buf[0] = '\0';
        }
        if (ImGui::IsKeyPressed(ImGuiKey_F5)) {
            insert_at_cursor(make_timestamp());
            toast = "Inserted timestamp.";
        }
        if (ImGui::IsKeyPressed(ImGuiKey_F1)) {
            open_shortcuts = true;
        }

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("PadRoot", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Offline Markdown Notes & Snippets";
            hb::ui::draw_brand_header("Pad", sub.c_str(), hb::ui::kAccentPad, portable, dark);
        }

        const float body_h = std::max(120.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 6.0f);
        ImGui::BeginChild("PadSide", ImVec2(264.0f, body_h), true);
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##search", "Search notes or #tag...", search_buf, sizeof(search_buf));
        ImGui::SetNextItemWidth(-62.0f);
        ImGui::InputTextWithHint("##newname", "New note...", new_name_buf, sizeof(new_name_buf));
        ImGui::SameLine();
        if (ImGui::Button("New")) {
            std::string nm = new_name_buf;
            std::error_code ec;
            for (std::size_t n = notes.size() + 1; nm.empty(); ++n) {
                const std::string free_name = "Note_" + std::to_string(n);
                if (!std::filesystem::exists(hb::pad::note_path(data_dir / "notes", free_name), ec)) nm = free_name;
            }
            open_or_create_note_by_name(nm);
            new_name_buf[0] = '\0';
        }

        if (!cached_tags.empty()) {
            ImGui::Separator();
            ImGui::TextDisabled("Tags");
            const float max_x = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
            for (std::size_t ti = 0; ti < cached_tags.size(); ++ti) {
                const auto& tag = cached_tags[ti];
                const bool active_tag = (cached_search == tag);
                if (active_tag) {
                    ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
                }
                if (hb::ui::compact_button(tag.c_str())) {
                    if (active_tag) search_buf[0] = '\0';
                    else std::snprintf(search_buf, sizeof(search_buf), "%s", tag.c_str());
                }
                if (active_tag) ImGui::PopStyleColor(2);
                if (ti + 1 < cached_tags.size()) {
                    const float next_w = ImGui::CalcTextSize(cached_tags[ti + 1].c_str()).x + 18.0f;
                    if (ImGui::GetItemRectMax().x + 4.0f + next_w < max_x) ImGui::SameLine(0.0f, 4.0f);
                }
            }
        }

        ImGui::Separator();
        ImGui::TextDisabled("Notes (right-click)");
        for (const auto& n : hb::pad::filter_notes(notes, search_buf)) {
            ImGui::PushID(hb::path_utf8(n.path).c_str());
            if (ImGui::Selectable(n.name.c_str(), n.path == active_path)) open_note(n.path);
            if (ImGui::BeginPopupContextItem("note_ctx")) {
                if (ImGui::MenuItem("Rename...")) {
                    ctx_target_path = n.path;
                    std::snprintf(rename_buf, sizeof(rename_buf), "%s", hb::path_utf8(n.path.stem()).c_str());
                    open_rename_modal = true;
                }
                if (ImGui::MenuItem("Delete")) {
                    const auto gone = n.path;
                    const std::string gone_name = n.name;
                    std::string why;
                    if (active_path == gone && dirty) save_active(true); // the Recycle Bin gets the latest text
                    if (hb::ui::move_to_recycle_bin(gone, &why)) {
                        notes = hb::pad::list_files(data_dir / "notes", ".md");
                        if (active_path == gone) {
                            active_path.clear();
                            dirty = external_modified = false;
                            if (!notes.empty()) open_note(notes.front().path);
                            else set_editor_text("");
                        }
                        tags_dirty = true;
                        toast = "Moved " + gone_name + " to the Recycle Bin.";
                        ImGui::EndPopup();
                        ImGui::PopID();
                        break; // the list just changed
                    }
                    toast = "Could not delete " + gone_name + ": " + why;
                }
                ImGui::EndPopup();
            }
            ImGui::PopID();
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
            if (hb::ui::compact_button("Copy")) {
                ImGui::SetClipboardText(hb::pad::load_text_file(s.path).c_str());
                toast = "Copied snippet: " + s.name;
            }
            ImGui::SameLine();
            if (hb::ui::compact_button("Ins")) {
                insert_at_cursor("\n" + hb::pad::load_text_file(s.path));
                toast = "Inserted snippet: " + s.name;
            }
            ImGui::SameLine();
            ImGui::TextUnformatted(s.name.c_str());
            ImGui::PopID();
        }
        ImGui::EndChild();

        ImGui::SameLine();
        ImGui::BeginChild("PadEditor", ImVec2(0, body_h), true);
        if (ImGui::Button(dirty ? "Save *" : "Save") && !active_path.empty()) save_active(false);
        hb::ui::same_line_wrap(76.0f, 6.0f);
        if (ImGui::Button("Copy All")) {
            ImGui::SetClipboardText(editor_buf.data());
            toast = "Copied note to clipboard.";
        }
        hb::ui::same_line_wrap(88.0f, 6.0f);
        if (ImGui::Button("Replace")) show_find_replace = !show_find_replace;
        hb::ui::same_line_wrap(84.0f, 6.0f);
        if (show_preview) {
            ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
        }
        if (ImGui::Button("Preview")) show_preview = !show_preview;
        if (show_preview) ImGui::PopStyleColor(2);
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
        hb::ui::same_line_wrap(92.0f, 6.0f);
        if (ImGui::Button("Export HTML") && !active_path.empty()) {
            static constexpr SDL_DialogFileFilter kHtml[] = {{"HTML Document", "html"}, {"All files", "*"}};
            const std::string def = hb::path_utf8(active_path.stem()) + ".html";
            hb::ui::show_save_dialog(on_html_save_picked, &html_pick, window, kHtml, 2, def.c_str());
        }
        hb::ui::same_line_wrap(98.0f, 6.0f);
        if (ImGui::Button("Open Folder")) hb::ui::open_path(data_dir);
        hb::ui::same_line_wrap(56.0f, 6.0f);
        if (ImGui::Button("Keys")) open_shortcuts = true;

        if (external_modified) {
            ImGui::PushStyleColor(ImGuiCol_Text, hb::ui::warn_fg(dark));
            ImGui::TextUnformatted("Modified externally on disk:");
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (hb::ui::compact_button("Reload")) open_note(active_path); // keeps what was typed as a copy
            ImGui::SameLine();
            if (hb::ui::compact_button("Keep Mine")) {
                std::error_code ec;
                active_disk_mtime = std::filesystem::last_write_time(active_path, ec);
                has_disk_mtime = !ec;
                external_modified = false;
                dirty = true;
                dirty_since = ImGui::GetTime();
            }
        }

        if (show_find_replace) {
            ImGui::Separator();
            ImGui::SetNextItemWidth(160.0f);
            ImGui::InputTextWithHint("##find_txt", "Find...", find_buf, sizeof(find_buf));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(160.0f);
            ImGui::InputTextWithHint("##repl_txt", "Replace with...", repl_buf, sizeof(repl_buf));
            ImGui::SameLine();
            if (ImGui::Button("Replace One") && find_buf[0] != '\0') {
                std::string body(editor_buf.data());
                const std::size_t p = body.find(find_buf);
                if (p != std::string::npos) {
                    body.replace(p, std::strlen(find_buf), repl_buf);
                    set_editor_text(body);
                    dirty = true;
                    dirty_since = ImGui::GetTime();
                    toast = "Replaced 1 occurrence.";
                } else {
                    toast = "Not found: " + std::string(find_buf);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Replace All") && find_buf[0] != '\0') {
                std::string body(editor_buf.data());
                const std::size_t n = replace_all_case_sensitive(body, find_buf, repl_buf);
                if (n > 0) {
                    set_editor_text(body);
                    dirty = true;
                    dirty_since = ImGui::GetTime();
                }
                toast = "Replaced " + std::to_string(n) + " occurrence(s).";
            }
            ImGui::SameLine();
            if (ImGui::Button("Close")) show_find_replace = false;
        }

        if (show_checklists) {
            const auto checks = parse_checklists(editor_buf.data());
            if (!checks.empty()) {
                const float chk_row_h = ImGui::GetFrameHeightWithSpacing();
                const float chk_h = std::min(165.0f, chk_row_h * static_cast<float>(checks.size()) + 16.0f);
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

        if (show_preview) {
            if (ImGui::BeginTable("PadSplit", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_BordersInnerV)) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
                if (ImGui::InputTextMultiline("##editor", editor_buf.data(), editor_buf.size(),
                                              ImVec2(-1.0f, -1.0f),
                                              ImGuiInputTextFlags_CallbackResize | ImGuiInputTextFlags_CallbackAlways | ImGuiInputTextFlags_CallbackCompletion | ImGuiInputTextFlags_AllowTabInput,
                                              editor_cursor_cb, &editor_cb)) {
                    dirty = true;
                    dirty_since = ImGui::GetTime();
                    tags_dirty = true;
                }
                editor_active = ImGui::IsItemActive();
                if (hb::ui::fonts().mono) ImGui::PopFont();

                ImGui::TableSetColumnIndex(1);
                ImGui::BeginChild("MdPreview", ImVec2(0.0f, -1.0f), true);
                const std::string clicked_wiki = draw_markdown_preview(editor_buf.data(), dark);
                ImGui::EndChild();
                if (!clicked_wiki.empty()) open_or_create_note_by_name(clicked_wiki);
                ImGui::EndTable();
            }
        } else {
            if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
            if (ImGui::InputTextMultiline("##editor", editor_buf.data(), editor_buf.size(),
                                          ImVec2(-1.0f, -1.0f),
                                          ImGuiInputTextFlags_CallbackResize | ImGuiInputTextFlags_CallbackAlways | ImGuiInputTextFlags_CallbackCompletion | ImGuiInputTextFlags_AllowTabInput,
                                          editor_cursor_cb, &editor_cb)) {
                dirty = true;
                dirty_since = ImGui::GetTime();
                tags_dirty = true;
            }
            editor_active = ImGui::IsItemActive();
            if (hb::ui::fonts().mono) ImGui::PopFont();
        }
        ImGui::EndChild();

        ImGui::Separator();
        const std::string_view sv(editor_buf.data());
        ImGui::TextDisabled("%s  |  %zu words · %zu chars  |  ",
                            hb::path_utf8(active_path.filename()).c_str(),
                            count_words(sv), sv.size());
        ImGui::SameLine();
        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "%s",
                           toast.empty() ? hb::path_utf8(data_dir).c_str() : toast.c_str());

        if (open_rename_modal) {
            ImGui::OpenPopup("Rename Note");
            open_rename_modal = false;
        }
        if (ImGui::BeginPopupModal("Rename Note", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextDisabled("New file name (without .md):");
            ImGui::SetNextItemWidth(280.0f);
            ImGui::InputText("##rename_stem", rename_buf, sizeof(rename_buf));
            if (ImGui::Button("Rename") && rename_buf[0] != '\0') {
                std::filesystem::path new_p;
                if (hb::pad::rename_text_file(ctx_target_path, rename_buf, new_p)) {
                    if (active_path == ctx_target_path) active_path = new_p;
                    notes = hb::pad::list_files(data_dir / "notes", ".md");
                    toast = "Renamed to " + hb::path_utf8(new_p.filename());
                    ImGui::CloseCurrentPopup();
                } else {
                    toast = "Not renamed: there is already a note with that name, or it is not allowed.";
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        if (open_switcher) {
            ImGui::OpenPopup("QuickSwitcher");
            open_switcher = false;
        }
        if (ImGui::BeginPopupModal("QuickSwitcher", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            ImGui::SetNextItemWidth(360.0f);
            const bool enter = ImGui::InputTextWithHint("##sw_q", "Jump to or create note...",
                                                        switcher_buf, sizeof(switcher_buf),
                                                        ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::Separator();
            const auto matches = hb::pad::filter_notes(notes, switcher_buf);
            bool picked = false;
            for (const auto& m : matches) {
                if (ImGui::Selectable(m.name.c_str(), false) || (enter && !picked)) {
                    picked = true;
                    open_note(m.path);
                    ImGui::CloseCurrentPopup();
                }
            }
            if (enter && !picked && switcher_buf[0] != '\0') {
                open_or_create_note_by_name(switcher_buf);
                ImGui::CloseCurrentPopup();
            }
            if (ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::Button("Close")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        hb::ui::draw_shortcuts_modal(open_shortcuts, "Pad", kShortcuts, sizeof(kShortcuts) / sizeof(kShortcuts[0]));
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

    if (screenshot_path.empty()) {
        prefs.set_bool("dark_theme", dark);
        prefs.set_bool("show_preview", show_preview);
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
