#include "hb/pdf/document.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
#include "hb/ui/screenshot.hpp"
#include "hb/ui/theme.hpp"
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
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

std::filesystem::path fs_path_from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

struct PendingPathPick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_path_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* state = static_cast<PendingPathPick*>(userdata);
    if (state == nullptr || filelist == nullptr || filelist[0] == nullptr || filelist[0][0] == '\0') {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->path = filelist[0];
        state->has_value = true;
    }
    SDL_Event ev{};
    ev.type = state->wake_event;
    SDL_PushEvent(&ev);
}

ImU32 rgba_to_imu32(std::uint32_t rgba, std::uint8_t alpha_override = 255, bool use_override = false) {
    const std::uint8_t r = static_cast<std::uint8_t>((rgba >> 24) & 0xFFu);
    const std::uint8_t g = static_cast<std::uint8_t>((rgba >> 16) & 0xFFu);
    const std::uint8_t b = static_cast<std::uint8_t>((rgba >> 8) & 0xFFu);
    const std::uint8_t a = use_override ? alpha_override : static_cast<std::uint8_t>(rgba & 0xFFu);
    return IM_COL32(r, g, b, a);
}

SDL_Texture* create_texture_from_bitmap(SDL_Renderer* renderer, const hb::pdf::PageBitmap& bmp) {
    if (renderer == nullptr || bmp.empty()) {
        return nullptr;
    }
    SDL_Texture* tex = SDL_CreateTexture(
        renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, bmp.width, bmp.height);
    if (tex == nullptr) {
        return nullptr;
    }
    SDL_SetTextureScaleMode(tex, SDL_SCALEMODE_LINEAR);
    SDL_UpdateTexture(tex, nullptr, bmp.bgra.data(), bmp.width * 4);
    return tex;
}

ImVec2 pdf_to_screen(float px, float py, float pw, float ph, ImVec2 origin, float zoom, int rot) {
    const float nx = px / pw;
    const float ny = (ph - py) / ph;
    float rx = nx, ry = ny;
    float dw = pw, dh = ph;
    switch (((rot % 4) + 4) % 4) {
        case 1: rx = 1.0f - ny; ry = nx; std::swap(dw, dh); break;
        case 2: rx = 1.0f - nx; ry = 1.0f - ny; break;
        case 3: rx = ny; ry = 1.0f - nx; std::swap(dw, dh); break;
        default: break;
    }
    return ImVec2(origin.x + rx * dw * zoom, origin.y + ry * dh * zoom);
}

std::pair<float, float> screen_to_pdf(ImVec2 s, float pw, float ph, ImVec2 origin, float zoom, int rot) {
    const int r = ((rot % 4) + 4) % 4;
    const float dw = (r == 1 || r == 3) ? ph : pw;
    const float dh = (r == 1 || r == 3) ? pw : ph;
    const float rx = (s.x - origin.x) / std::max(0.001f, dw * zoom);
    const float ry = (s.y - origin.y) / std::max(0.001f, dh * zoom);
    float nx = rx, ny = ry;
    switch (r) {
        case 1: nx = ry; ny = 1.0f - rx; break;
        case 2: nx = 1.0f - rx; ny = 1.0f - ry; break;
        case 3: nx = 1.0f - ry; ny = rx; break;
        default: break;
    }
    return {nx * pw, ph - ny * ph};
}

enum class ToolMode : int {
    Pan = 0,
    Select = 1,
    CopySection = 2,
    PasteSection = 3,
    AddText = 4,
    Comment = 5,
    Highlight = 6,
    Box = 7,
    Cloud = 8,
    Arrow = 9,
    Freehand = 10,
    Measure = 11,
    Calibrate = 12,
    CopyText = 13,
    Area = 14,
    Count = 15,
    Callout = 16,
};

struct ColorSwatch {
    const char* name;
    std::uint32_t rgba;
};

static constexpr ColorSwatch kPalette[] = {
    {"Red",    0xE11D48FFu},
    {"Blue",   0x2563EBFFu},
    {"Yellow", 0xEAB308FFu},
    {"Green",  0x16A34AFFu},
    {"Black",  0x111827FFu},
    {"White",  0xFFFFFFFFu},
};

struct PdfAppState {
    bool portable = false;
    bool dark_theme = true;
    hb::pdf::PdfDocument doc;
    hb::pdf::PdfDocument compare_doc; // optional external Rev A/B comparison PDF

    int current_page = 0;
    int page_jump_input = 1;
    int rotation = 0;
    float zoom = 1.0f;
    float pan_x = 20.0f;
    float pan_y = 20.0f;
    bool request_fit_width = true;
    bool request_fit_page = false;

    // Pin / Freeze / Split / Visual Diff state
    int pinned_page = -1;
    bool split_view = false;
    bool sync_split_pan = true;
    bool diff_overlay = false;
    float pinned_zoom = 1.0f;
    float pinned_pan_x = 20.0f;
    float pinned_pan_y = 20.0f;

    // Texture caches
    SDL_Texture* page_tex = nullptr;
    int cached_page = -1;
    int cached_rot = -1;
    int cached_zoom_bucket = -1;
    float page_w_pts = 612.0f;
    float page_h_pts = 792.0f;

    SDL_Texture* pinned_tex = nullptr;
    int p_cached_page = -1;
    int p_cached_rot = -1;
    int p_cached_zoom_bucket = -1;
    float pinned_w_pts = 612.0f;
    float pinned_h_pts = 792.0f;

    SDL_Texture* diff_tex = nullptr;
    int d_cached_a = -1;
    int d_cached_b = -1;
    int d_cached_rot = -1;
    int d_cached_zoom_bucket = -1;

    std::unordered_map<std::uint32_t, SDL_Texture*> stamp_textures;

    // Tools & markups
    ToolMode tool = ToolMode::Pan;
    int color_idx = 0;
    float stroke_width = 2.5f;
    float font_size = 13.0f;
    std::vector<hb::pdf::MarkupItem> markups;
    std::uint32_t next_markup_id = 1;
    std::uint32_t selected_markup_id = 0;
    bool unsaved_changes = false;

    // Scale calibration (default architectural 1/4" = 1'-0" -> 18 PDF pts/ft)
    float pts_per_unit = 18.0f;
    bool measure_metric = false;
    int scale_preset_idx = 1; // 1/4" = 1'-0"
    int sheet_filter_mode = 0; // 0 = Normal, 1 = Dim, 2 = Blueprint Invert
    bool open_shortcuts = false;
    PendingPathPick save_flat_pick;

    struct ToolPreset {
        std::string name;
        int tool_mode = 0;
        int color_idx = 0;
        float stroke_width = 2.5f;
        float font_size = 13.0f;
    };
    std::vector<ToolPreset> tool_chest = {
        {"Electrical - Red", static_cast<int>(ToolMode::Box), 0, 2.5f, 13.0f},
        {"Plumbing - Blue", static_cast<int>(ToolMode::Arrow), 1, 2.5f, 13.0f},
        {"HVAC - Green", static_cast<int>(ToolMode::Callout), 3, 2.5f, 13.0f},
        {"RFI Cloud - Red", static_cast<int>(ToolMode::Cloud), 0, 2.2f, 13.0f},
        {"Field Note - Amber", static_cast<int>(ToolMode::Comment), 2, 2.0f, 13.0f},
    };
    char new_preset_buf[64]{};

    std::unordered_map<int, SDL_Texture*> thumb_textures;
    void clear_thumb_textures() {
        for (auto& [pg, tx] : thumb_textures) {
            if (tx != nullptr) SDL_DestroyTexture(tx);
        }
        thumb_textures.clear();
    }
    float pending_cal_dist_pts = 0.0f;
    float cal_input_value = 24.0f;
    bool open_cal_modal = false;

    // Undo / Redo markup stack (snapshots before mutations, capped at 40)
    std::vector<std::vector<hb::pdf::MarkupItem>> undo_stack;
    std::vector<std::vector<hb::pdf::MarkupItem>> redo_stack;
    void push_undo() {
        undo_stack.push_back(markups);
        if (undo_stack.size() > 40) undo_stack.erase(undo_stack.begin());
        redo_stack.clear();
    }
    bool undo() {
        if (undo_stack.empty()) return false;
        redo_stack.push_back(markups);
        markups = std::move(undo_stack.back());
        undo_stack.pop_back();
        selected_markup_id = 0;
        clear_stamp_textures();
        unsaved_changes = true;
        return true;
    }
    bool redo() {
        if (redo_stack.empty()) return false;
        undo_stack.push_back(markups);
        markups = std::move(redo_stack.back());
        redo_stack.pop_back();
        selected_markup_id = 0;
        clear_stamp_textures();
        unsaved_changes = true;
        return true;
    }

    // Background page +/- 1 pre-render cache
    std::mutex prefetch_mutex;
    int prefetch_page = -1;
    int prefetch_rot = -1;
    int prefetch_bucket = -1;
    hb::pdf::PageBitmap prefetch_bmp;
    std::thread prefetch_worker;
    ~PdfAppState() { if (prefetch_worker.joinable()) prefetch_worker.join(); }
    void kick_prefetch(int page_idx, float z, int rot) {
        if (!doc.is_open() || page_idx < 0 || page_idx >= doc.page_count()) return;
        const int zb = static_cast<int>(std::round(z * 100.0f));
        {
            std::lock_guard<std::mutex> lock(prefetch_mutex);
            if (prefetch_page == page_idx && prefetch_rot == rot && std::abs(prefetch_bucket - zb) < 10) return;
        }
        if (prefetch_worker.joinable()) prefetch_worker.join();
        prefetch_worker = std::thread([this, page_idx, z, rot, zb]() {
            auto bmp = doc.render_page(page_idx, z, rot);
            std::lock_guard<std::mutex> lock(prefetch_mutex);
            prefetch_page = page_idx;
            prefetch_rot = rot;
            prefetch_bucket = zb;
            prefetch_bmp = std::move(bmp);
        });
    }

    // Active drag state
    bool dragging_pan = false;
    bool dragging_create = false;
    bool dragging_move = false;
    bool dragging_resize = false;
    float drag_start_px = 0.0f;
    float drag_start_py = 0.0f;
    hb::pdf::PdfRect drag_orig_rect{};
    hb::pdf::MarkupItem active_draft{};

    // Copy / Paste snapshot clipboard
    hb::pdf::PageBitmap clip_bitmap;
    float clip_w_pts = 0.0f;
    float clip_h_pts = 0.0f;

    // Text / comment popup editor
    bool open_text_editor = false;
    std::uint32_t edit_markup_id = 0;
    char edit_buf[1024]{};

    // Page Organizer modal
    bool open_pages_modal = false;
    char extract_range_buf[128] = "1";
    std::filesystem::path pending_merge_src;

    // Sidebar state
    bool show_sidebar = true;
    int force_side_tab = -1;
    char bookmark_title_buf[128]{};
    char markup_filter_buf[128]{};
    std::vector<hb::pdf::BookmarkItem> outline_bookmarks;
    std::vector<hb::pdf::BookmarkItem> custom_bookmarks;

    char search_buf[128]{};
    bool search_match_case = false;
    std::vector<hb::pdf::SearchMatch> search_matches;
    int active_match_idx = -1;

    // Area polygon takeoff draft & on-disk reload watch
    std::vector<std::pair<float, float>> area_draft_pts;
    int next_count_num = 1;
    double next_mtime_check_sec = 0.0;
    bool disk_changed_banner = false;

    PendingPathPick open_pick;
    PendingPathPick save_pick;
    PendingPathPick compare_pick;
    PendingPathPick export_png_pick;
    PendingPathPick export_csv_pick;
    PendingPathPick export_md_pick;
    PendingPathPick extract_save_pick;
    PendingPathPick merge_open_pick;
    PendingPathPick merge_save_pick;
    std::string toast_msg;
    double toast_until = 0.0;

    void show_toast(std::string msg, double secs = 4.5) {
        toast_msg = std::move(msg);
        toast_until = ImGui::GetTime() + secs;
    }

    void clear_caches() {
        if (page_tex != nullptr) { SDL_DestroyTexture(page_tex); page_tex = nullptr; }
        if (pinned_tex != nullptr) { SDL_DestroyTexture(pinned_tex); pinned_tex = nullptr; }
        if (diff_tex != nullptr) { SDL_DestroyTexture(diff_tex); diff_tex = nullptr; }
        cached_page = p_cached_page = d_cached_a = d_cached_b = -1;
        cached_rot = p_cached_rot = d_cached_rot = -1;
        cached_zoom_bucket = p_cached_zoom_bucket = d_cached_zoom_bucket = -1;
        clear_thumb_textures();
    }

    void clear_stamp_textures() {
        for (auto& [id, tex] : stamp_textures) {
            if (tex != nullptr) SDL_DestroyTexture(tex);
        }
        stamp_textures.clear();
    }

    hb::pdf::MarkupItem* find_markup(std::uint32_t id) {
        for (auto& m : markups) {
            if (m.id == id) return &m;
        }
        return nullptr;
    }

    void erase_markup(std::uint32_t id) {
        push_undo();
        auto it = stamp_textures.find(id);
        if (it != stamp_textures.end()) {
            if (it->second != nullptr) SDL_DestroyTexture(it->second);
            stamp_textures.erase(it);
        }
        markups.erase(std::remove_if(markups.begin(), markups.end(),
                                     [id](const auto& m) { return m.id == id; }),
                      markups.end());
        if (selected_markup_id == id) selected_markup_id = 0;
        unsaved_changes = true;
    }

    bool open_file(const std::filesystem::path& p) {
        std::string err;
        if (!doc.open(p, &err)) {
            show_toast("Open failed: " + err);
            return false;
        }
        clear_caches();
        clear_stamp_textures();
        undo_stack.clear();
        redo_stack.clear();
        markups = doc.saved_markups();
        next_count_num = 1;
        for (auto& m : markups) {
            m.id = next_markup_id++;
            if (m.kind == hb::pdf::MarkupKind::CountPin) {
                next_count_num = std::max(next_count_num, std::atoi(m.text.c_str()) + 1);
            }
        }
        area_draft_pts.clear();
        disk_changed_banner = false;
        selected_markup_id = 0;
        unsaved_changes = false;
        current_page = 0;
        page_jump_input = 1;
        pinned_page = -1;
        split_view = false;
        diff_overlay = false;
        rotation = 0;
        request_fit_page = true;
        outline_bookmarks = doc.read_outline();
        custom_bookmarks = hb::pdf::load_custom_bookmarks(p);
        search_matches.clear();
        active_match_idx = -1;
        show_toast("Opened " + p.filename().string() + " (" + std::to_string(doc.page_count()) + " pages" +
                   (markups.empty() ? "" : ", " + std::to_string(markups.size()) + " editable markups") + ")");
        return true;
    }

    // Reloads a file that changed on disk. Unsaved work wins over the disk version of the same
    // markup; markups someone else added in the meantime are brought in.
    bool reload_file() {
        const auto p = doc.path();
        const bool had_unsaved = unsaved_changes;
        const auto mine = markups;
        std::vector<std::string> known;
        for (const auto& m : doc.saved_markups()) known.push_back(m.uid);
        for (const auto& m : mine) known.push_back(m.uid);
        if (!open_file(p)) return false;
        if (had_unsaved) {
            const auto disk = std::move(markups);
            markups = mine;
            for (const auto& m : disk) {
                if (std::find(known.begin(), known.end(), m.uid) == known.end()) markups.push_back(m);
            }
            unsaved_changes = true;
        }
        return true;
    }

    // Gives new markups their permanent identity, so the saved copy and this session agree on it.
    void name_markups() {
        for (auto& m : markups) {
            if (m.uid.empty()) m.uid = hb::pdf::make_markup_uid();
        }
    }

    void go_to_page(int idx) {
        if (!doc.is_open()) return;
        const int clamped = std::clamp(idx, 0, std::max(0, doc.page_count() - 1));
        if (clamped != current_page) {
            current_page = clamped;
            page_jump_input = clamped + 1;
            selected_markup_id = 0;
            dragging_create = dragging_move = dragging_resize = false;
        }
    }

    void flip_with_pinned() {
        if (pinned_page < 0 || !doc.is_open()) return;
        std::swap(current_page, pinned_page);
        page_jump_input = current_page + 1;
        selected_markup_id = 0;
        show_toast("Flipped to Page " + std::to_string(current_page + 1) +
                   " (Pinned: Page " + std::to_string(pinned_page + 1) + ")", 2.5);
    }

    void paste_clipboard_at(float pdf_x, float pdf_y) {
        if (clip_bitmap.empty() || !doc.is_open()) {
            show_toast("Nothing copied yet - use Copy Section first.");
            return;
        }
        hb::pdf::MarkupItem item{};
        item.id = next_markup_id++;
        item.page_index = current_page;
        item.kind = hb::pdf::MarkupKind::StampPaste;
        item.rect = hb::pdf::PdfRect{pdf_x, pdf_y - clip_h_pts, pdf_x + clip_w_pts, pdf_y};
        item.stamp_bitmap = clip_bitmap;
        item.text = "Pasted Section";
        markups.push_back(std::move(item));
        selected_markup_id = markups.back().id;
        unsaved_changes = true;
        tool = ToolMode::Select;
    }

    void run_search() {
        if (!doc.is_open() || search_buf[0] == '\0') {
            search_matches.clear();
            active_match_idx = -1;
            return;
        }
        search_matches = doc.search_text(search_buf, search_match_case, 500);
        if (!search_matches.empty()) {
            active_match_idx = 0;
            go_to_page(search_matches[0].page_index);
        } else {
            active_match_idx = -1;
            show_toast("No search matches found.");
        }
    }
};

void draw_markup_on_canvas(PdfAppState& app,
                           SDL_Renderer* renderer,
                           ImDrawList* dl,
                           const hb::pdf::MarkupItem& m,
                           bool selected,
                           float pw, float ph,
                           ImVec2 page_origin, float zoom, int rot) {
    const hb::pdf::PdfRect nr = m.rect.normalized();
    const ImVec2 p0 = pdf_to_screen(nr.left, nr.top, pw, ph, page_origin, zoom, rot);
    const ImVec2 p1 = pdf_to_screen(nr.right, nr.bottom, pw, ph, page_origin, zoom, rot);
    const ImVec2 mn(std::min(p0.x, p1.x), std::min(p0.y, p1.y));
    const ImVec2 mx(std::max(p0.x, p1.x), std::max(p0.y, p1.y));
    const ImU32 col = rgba_to_imu32(m.color_rgba);
    const float sw = std::max(1.0f, m.stroke_width * zoom);

    switch (m.kind) {
        case hb::pdf::MarkupKind::StampPaste: {
            auto it = app.stamp_textures.find(m.id);
            if (it == app.stamp_textures.end() && !m.stamp_bitmap.empty()) {
                SDL_Texture* t = create_texture_from_bitmap(renderer, m.stamp_bitmap);
                if (t != nullptr) it = app.stamp_textures.emplace(m.id, t).first;
            }
            if (it != app.stamp_textures.end() && it->second != nullptr) {
                dl->AddImage(reinterpret_cast<ImTextureID>(it->second), mn, mx);
            }
            dl->AddRect(mn, mx, selected ? IM_COL32(37, 99, 235, 255) : IM_COL32(100, 116, 139, 140),
                        0.0f, 0, selected ? 2.0f : 1.0f);
            break;
        }
        case hb::pdf::MarkupKind::Highlight:
            dl->AddRectFilled(mn, mx, rgba_to_imu32(m.color_rgba, 96, true));
            break;
        case hb::pdf::MarkupKind::BoxRect:
            dl->AddRect(mn, mx, col, 0.0f, 0, sw);
            break;
        case hb::pdf::MarkupKind::RevisionCloud: {
            const float arc_r = std::max(8.0f, m.stroke_width * 4.5f);
            const auto pts = hb::pdf::generate_revision_cloud_points(nr, arc_r);
            if (pts.size() >= 3) {
                std::vector<ImVec2> spts;
                spts.reserve(pts.size());
                for (const auto& [px, py] : pts) {
                    spts.push_back(pdf_to_screen(px, py, pw, ph, page_origin, zoom, rot));
                }
                dl->AddPolyline(spts.data(), static_cast<int>(spts.size()), col, ImDrawFlags_Closed, sw);
            }
            break;
        }
        case hb::pdf::MarkupKind::MeasureLine: {
            const ImVec2 s0 = pdf_to_screen(m.rect.left, m.rect.bottom, pw, ph, page_origin, zoom, rot);
            const ImVec2 s1 = pdf_to_screen(m.rect.right, m.rect.top, pw, ph, page_origin, zoom, rot);
            const float dx = s1.x - s0.x, dy = s1.y - s0.y;
            const float len = std::hypot(dx, dy);
            if (len > 1.0f) {
                const float nx = -dy / len, ny = dx / len;
                const float tick = std::max(5.0f, sw * 3.0f);
                dl->AddLine(s0, s1, col, sw);
                dl->AddLine(ImVec2(s0.x - nx * tick, s0.y - ny * tick),
                            ImVec2(s0.x + nx * tick, s0.y + ny * tick), col, sw);
                dl->AddLine(ImVec2(s1.x - nx * tick, s1.y - ny * tick),
                            ImVec2(s1.x + nx * tick, s1.y + ny * tick), col, sw);
                if (!m.text.empty()) {
                    ImFont* font = ImGui::GetFont();
                    const float fsz = std::max(11.0f, m.font_size * zoom);
                    const ImVec2 tsz = font->CalcTextSizeA(fsz, 1000.0f, 0.0f, m.text.c_str());
                    const ImVec2 tpos((s0.x + s1.x - tsz.x) * 0.5f, (s0.y + s1.y) * 0.5f - tsz.y - 4.0f);
                    dl->AddRectFilled(ImVec2(tpos.x - 3, tpos.y - 1),
                                      ImVec2(tpos.x + tsz.x + 3, tpos.y + tsz.y + 1),
                                      IM_COL32(255, 255, 255, 230), 2.0f);
                    dl->AddText(font, fsz, tpos, col, m.text.c_str());
                }
            }
            break;
        }
        case hb::pdf::MarkupKind::Arrow: {
            const ImVec2 s0 = pdf_to_screen(m.rect.left, m.rect.bottom, pw, ph, page_origin, zoom, rot);
            const ImVec2 s1 = pdf_to_screen(m.rect.right, m.rect.top, pw, ph, page_origin, zoom, rot);
            const float dx = s1.x - s0.x, dy = s1.y - s0.y;
            const float len = std::hypot(dx, dy);
            dl->AddLine(s0, s1, col, sw);
            if (len > 1.0f) {
                const float ux = dx / len, uy = dy / len;
                const float head = std::max(8.0f, sw * 4.5f), wing = head * 0.55f;
                const float bx = s1.x - ux * head, by = s1.y - uy * head;
                dl->AddTriangleFilled(s1, ImVec2(bx - uy * wing, by + ux * wing),
                                      ImVec2(bx + uy * wing, by - ux * wing), col);
            }
            break;
        }
        case hb::pdf::MarkupKind::Freehand:
            for (std::size_t i = 1; i < m.points.size(); ++i) {
                const ImVec2 a = pdf_to_screen(m.points[i - 1].first, m.points[i - 1].second, pw, ph, page_origin, zoom, rot);
                const ImVec2 b = pdf_to_screen(m.points[i].first, m.points[i].second, pw, ph, page_origin, zoom, rot);
                dl->AddLine(a, b, col, sw);
            }
            break;
        case hb::pdf::MarkupKind::TextBox: {
            ImFont* font = ImGui::GetFont();
            const float px_font = std::max(10.0f, m.font_size * zoom);
            dl->AddText(font, px_font, mn, col, m.text.c_str());
            if (selected) {
                dl->AddRect(ImVec2(mn.x - 2, mn.y - 2), ImVec2(mx.x + 2, mx.y + 2),
                            IM_COL32(37, 99, 235, 220), 2.0f, 0, 1.5f);
            }
            break;
        }
        case hb::pdf::MarkupKind::CommentNote: {
            const ImVec2 note_max(mn.x + 22.0f, mn.y + 22.0f);
            dl->AddRectFilled(mn, note_max, col, 3.0f);
            dl->AddRect(mn, note_max, IM_COL32(15, 23, 42, 220), 3.0f, 0, 1.5f);
            dl->AddText(ImVec2(mn.x + 7.0f, mn.y + 3.0f), IM_COL32(255, 255, 255, 255), "!");
            if (!m.text.empty() && ImGui::IsMouseHoveringRect(mn, note_max)) {
                ImGui::BeginTooltip();
                ImGui::TextWrapped("%s", m.text.c_str());
                ImGui::EndTooltip();
            }
            break;
        }
        case hb::pdf::MarkupKind::AreaPolygon: {
            if (m.points.size() >= 3) {
                std::vector<ImVec2> spts;
                spts.reserve(m.points.size());
                float cx = 0.0f, cy = 0.0f;
                for (const auto& [px, py] : m.points) {
                    const ImVec2 sp = pdf_to_screen(px, py, pw, ph, page_origin, zoom, rot);
                    spts.push_back(sp);
                    cx += sp.x;
                    cy += sp.y;
                }
                cx /= static_cast<float>(spts.size());
                cy /= static_cast<float>(spts.size());
                dl->AddConvexPolyFilled(spts.data(), static_cast<int>(spts.size()),
                                        rgba_to_imu32(m.color_rgba, 48, true));
                dl->AddPolyline(spts.data(), static_cast<int>(spts.size()), col, ImDrawFlags_Closed, sw);
                if (!m.text.empty()) {
                    ImFont* font = ImGui::GetFont();
                    const float fsz = std::max(11.0f, m.font_size * zoom);
                    const ImVec2 tsz = font->CalcTextSizeA(fsz, 1000.0f, 0.0f, m.text.c_str());
                    const ImVec2 tpos(cx - tsz.x * 0.5f, cy - tsz.y * 0.5f);
                    dl->AddRectFilled(ImVec2(tpos.x - 4, tpos.y - 2),
                                      ImVec2(tpos.x + tsz.x + 4, tpos.y + tsz.y + 2),
                                      IM_COL32(255, 255, 255, 232), 2.0f);
                    dl->AddText(font, fsz, tpos, col, m.text.c_str());
                }
            }
            break;
        }
        case hb::pdf::MarkupKind::CountPin: {
            const ImVec2 c((mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f);
            const float rad = std::max(10.0f, 11.0f * zoom);
            dl->AddCircleFilled(c, rad, col, 20);
            dl->AddCircle(c, rad, IM_COL32(255, 255, 255, 235), 20, 1.5f);
            if (!m.text.empty()) {
                ImFont* font = ImGui::GetFont();
                const float fsz = std::max(10.0f, rad * 0.95f);
                const ImVec2 tsz = font->CalcTextSizeA(fsz, 100.0f, 0.0f, m.text.c_str());
                dl->AddText(font, fsz, ImVec2(c.x - tsz.x * 0.5f, c.y - tsz.y * 0.5f),
                            IM_COL32(255, 255, 255, 255), m.text.c_str());
            }
            break;
        }
        case hb::pdf::MarkupKind::Callout: {
            const ImVec2 tip = pdf_to_screen(m.rect.left, m.rect.bottom, pw, ph, page_origin, zoom, rot);
            const ImVec2 tail = pdf_to_screen(m.rect.right, m.rect.top, pw, ph, page_origin, zoom, rot);
            const float dx = tip.x - tail.x, dy = tip.y - tail.y;
            const float len = std::hypot(dx, dy);
            dl->AddLine(tail, tip, col, sw);
            if (len > 1.0f) {
                const float ux = dx / len, uy = dy / len;
                const float head = std::max(8.0f, sw * 4.2f), wing = head * 0.52f;
                const float bx = tip.x - ux * head, by = tip.y - uy * head;
                dl->AddTriangleFilled(tip, ImVec2(bx - uy * wing, by + ux * wing),
                                      ImVec2(bx + uy * wing, by - ux * wing), col);
            }
            if (!m.text.empty()) {
                ImFont* font = ImGui::GetFont();
                const float fsz = std::max(11.0f, m.font_size * zoom);
                const ImVec2 tsz = font->CalcTextSizeA(fsz, 260.0f, 0.0f, m.text.c_str());
                const ImVec2 box_min(tail.x + 2.0f, tail.y - tsz.y * 0.5f - 3.0f);
                const ImVec2 box_max(box_min.x + tsz.x + 8.0f, box_min.y + tsz.y + 6.0f);
                dl->AddRectFilled(box_min, box_max, IM_COL32(255, 255, 255, 238), 2.0f);
                dl->AddRect(box_min, box_max, col, 2.0f, 0, 1.4f);
                dl->AddText(font, fsz, ImVec2(box_min.x + 4.0f, box_min.y + 3.0f), col, m.text.c_str(), nullptr, 260.0f);
            }
            break;
        }
    }

    if (selected && (m.kind == hb::pdf::MarkupKind::StampPaste ||
                     m.kind == hb::pdf::MarkupKind::BoxRect ||
                     m.kind == hb::pdf::MarkupKind::RevisionCloud ||
                     m.kind == hb::pdf::MarkupKind::Highlight)) {
        dl->AddRect(mn, mx, IM_COL32(59, 130, 246, 255), 0.0f, 0, 1.5f);
        dl->AddRectFilled(ImVec2(mx.x - 5, mx.y - 5), ImVec2(mx.x + 5, mx.y + 5), IM_COL32(59, 130, 246, 255));
    }
}

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string_view(argv[i]) == "--version") {
            std::printf("%s\n", hb::kVersion);
            return 0;
        }
    }

    PdfAppState app;
    app.portable = hb::is_portable_mode(argc, argv);
    const auto prefs_path = hb::resolve_config_dir("PDF", app.portable) / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    app.dark_theme = prefs.get_bool("dark_theme", true);
    const int init_w = std::clamp(prefs.get_int("win_w", 1360), 1024, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 820), 680, 1600);

    // Parse CLI flags early so --screenshot can skip VSync & use software renderer.
    std::string screenshot_path;
    bool demo_verify = false;
    bool start_split = false;
    bool start_diff = false;
    std::string side_tab_arg;
    std::string open_pdf_arg;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) continue;
        const std::string_view arg(argv[i]);
        if (arg == "--portable") continue;
        if (arg == "--light") { app.dark_theme = false; continue; }
        if (arg == "--demo-verify") { demo_verify = true; continue; }
        if (arg == "--split") { start_split = true; continue; }
        if (arg == "--diff") { start_diff = true; continue; }
        if (arg == "--screenshot" && i + 1 < argc) { screenshot_path = argv[++i]; continue; }
        if (arg == "--tab" && i + 1 < argc) { side_tab_arg = argv[++i]; continue; }
        if (!arg.empty() && arg[0] != '-') { open_pdf_arg = std::string(arg); }
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        return 1;
    }

    const auto wake_evt = static_cast<SDL_EventType>(SDL_RegisterEvents(1));
    app.open_pick.wake_event = wake_evt;
    app.save_pick.wake_event = wake_evt;
    app.save_flat_pick.wake_event = wake_evt;
    app.compare_pick.wake_event = wake_evt;
    app.export_png_pick.wake_event = wake_evt;
    app.export_csv_pick.wake_event = wake_evt;
    app.export_md_pick.wake_event = wake_evt;
    app.extract_save_pick.wake_event = wake_evt;
    app.merge_open_pick.wake_event = wake_evt;
    app.merge_save_pick.wake_event = wake_evt;

    std::string title = std::string("HazardBytes PDF v") + hb::kVersion;
    if (app.portable) title += " [Portable]";

    SDL_Window* window = SDL_CreateWindow(
        title.c_str(), init_w, init_h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window == nullptr) {
        SDL_Quit();
        return 1;
    }
    SDL_SetWindowMinimumSize(window, 1024, 680);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software");
    if (renderer == nullptr) renderer = SDL_CreateRenderer(window, nullptr);
    if (renderer == nullptr) {
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;

    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(app.dark_theme, hb::ui::kAccentPdf);

    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    if (!open_pdf_arg.empty()) app.open_file(fs_path_from_utf8(open_pdf_arg));
    if (side_tab_arg == "bookmarks") app.force_side_tab = 0;
    else if (side_tab_arg == "search") app.force_side_tab = 1;
    else if (side_tab_arg == "markups") app.force_side_tab = 2;

    if (demo_verify && app.doc.is_open()) {
        app.custom_bookmarks = {
            {"A1.01 Floor Plan", 0, 0, true},
            {"S2.01 Foundation Details", std::min(1, app.doc.page_count() - 1), 0, true},
        };
        std::snprintf(app.search_buf, sizeof(app.search_buf), "FOOTING");
        app.run_search();
        app.pinned_page = 0;
        app.go_to_page(start_split || start_diff ? std::min(1, app.doc.page_count() - 1) : 0);
        app.split_view = start_split;
        app.diff_overlay = start_diff;
        app.request_fit_page = true;

        const hb::pdf::PdfRect src_box{55.0f, 120.0f, 265.0f, 260.0f};
        const auto crop = app.doc.copy_region(0, src_box, 2.0f);
        if (!crop.empty()) {
            hb::pdf::MarkupItem paste{};
            paste.id = app.next_markup_id++;
            paste.page_index = 0;
            paste.kind = hb::pdf::MarkupKind::StampPaste;
            paste.rect = hb::pdf::PdfRect{310.0f, 470.0f, 540.0f, 623.0f};
            paste.stamp_bitmap = crop;
            paste.text = "Pasted Detail F1";
            app.markups.push_back(std::move(paste));
        }

        hb::pdf::MarkupItem cloud{};
        cloud.id = app.next_markup_id++;
        cloud.page_index = 0;
        cloud.kind = hb::pdf::MarkupKind::RevisionCloud;
        cloud.rect = hb::pdf::PdfRect{55.0f, 120.0f, 265.0f, 260.0f};
        cloud.color_rgba = 0xE11D48FFu;
        cloud.stroke_width = 2.2f;
        cloud.text = "Rev Cloud Detail F1";
        app.markups.push_back(cloud);

        hb::pdf::MarkupItem meas{};
        meas.id = app.next_markup_id++;
        meas.page_index = 0;
        meas.kind = hb::pdf::MarkupKind::MeasureLine;
        meas.rect = hb::pdf::PdfRect{60.0f, 405.0f, 280.0f, 405.0f};
        meas.color_rgba = 0x2563EBFFu;
        meas.stroke_width = 2.0f;
        meas.font_size = 13.0f;
        meas.text = hb::pdf::format_measurement(220.0f, 220.0f / 24.0f, false);
        app.markups.push_back(meas);

        hb::pdf::MarkupItem note{};
        note.id = app.next_markup_id++;
        note.page_index = 0;
        note.kind = hb::pdf::MarkupKind::CommentNote;
        note.rect = hb::pdf::PdfRect{520.0f, 620.0f, 542.0f, 642.0f};
        note.color_rgba = 0xEAB308FFu;
        note.text = "RFI-04: Confirm rebar lap length with SE";
        app.markups.push_back(note);

        hb::pdf::MarkupItem area{};
        area.id = app.next_markup_id++;
        area.page_index = 0;
        area.kind = hb::pdf::MarkupKind::AreaPolygon;
        area.points = {{60.0f, 430.0f}, {220.0f, 430.0f}, {220.0f, 540.0f}, {60.0f, 540.0f}};
        area.color_rgba = 0x16A34AFFu;
        area.stroke_width = 1.8f;
        area.font_size = 11.0f;
        const auto [a_pts2, p_pts] = hb::pdf::compute_polygon_area_perimeter_pts(area.points);
        area.text = hb::pdf::format_area_perimeter(a_pts2, p_pts, app.pts_per_unit, app.measure_metric);
        app.markups.push_back(area);

        hb::pdf::MarkupItem pin{};
        pin.id = app.next_markup_id++;
        pin.page_index = 0;
        pin.kind = hb::pdf::MarkupKind::CountPin;
        pin.rect = hb::pdf::PdfRect{188.0f, 438.0f, 210.0f, 460.0f};
        pin.color_rgba = 0xE11D48FFu;
        pin.text = std::to_string(app.next_count_num++);
        app.markups.push_back(pin);
        app.unsaved_changes = true;
    }

    bool running = true;
    bool needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 8;
    int frame_counter = 0;

    while (running) {
        const bool has_toast = !app.toast_msg.empty() && ImGui::GetTime() < app.toast_until;
        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : ((idle_frames > 0 || has_toast)
                                       ? SDL_WaitEventTimeout(&ev, idle_frames > 0 ? 16 : 250)
                                       : SDL_WaitEvent(&ev));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT) running = false;
                else if (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                         ev.window.windowID == SDL_GetWindowID(window)) running = false;
                else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                }
                else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data != nullptr) {
                    app.open_file(fs_path_from_utf8(ev.drop.data));
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        auto take_pick = [](PendingPathPick& p) -> std::string {
            std::lock_guard<std::mutex> lock(p.mutex);
            if (!p.has_value) return {};
            p.has_value = false;
            return std::move(p.path);
        };
        if (std::string op = take_pick(app.open_pick); !op.empty()) {
            app.open_file(fs_path_from_utf8(op));
            needs_redraw = true;
        }
        if (std::string sp = take_pick(app.save_pick); !sp.empty() && app.doc.is_open()) {
            std::string err;
            app.name_markups();
            app.show_toast(app.doc.save_copy(fs_path_from_utf8(sp), app.markups, &err, false)
                               ? ("Saved PDF: " + sp)
                               : ("Save failed: " + err));
            if (err.empty()) app.unsaved_changes = false;
            needs_redraw = true;
        }
        if (std::string fp = take_pick(app.save_flat_pick); !fp.empty() && app.doc.is_open()) {
            std::string err;
            app.show_toast(app.doc.save_copy(fs_path_from_utf8(fp), app.markups, &err, true)
                               ? ("Saved Flattened Submittal PDF: " + fp)
                               : ("Flatten save failed: " + err));
            if (err.empty()) app.unsaved_changes = false;
            needs_redraw = true;
        }
        if (std::string cp = take_pick(app.compare_pick); !cp.empty()) {
            std::string err;
            if (app.compare_doc.open(fs_path_from_utf8(cp), &err, false)) {
                app.clear_caches();
                app.pinned_page = std::min(app.current_page, std::max(0, app.compare_doc.page_count() - 1));
                app.diff_overlay = true;
                app.split_view = false;
                app.request_fit_page = true;
                app.show_toast("Comparing against: " + fs_path_from_utf8(cp).filename().string());
            } else {
                app.show_toast("Compare open failed: " + err);
            }
            needs_redraw = true;
        }
        if (std::string png_p = take_pick(app.export_png_pick); !png_p.empty() && app.doc.is_open()) {
            std::string err;
            app.show_toast(app.doc.export_page_png(app.current_page, std::max(1.5f, app.zoom),
                                                   app.rotation, app.markups, fs_path_from_utf8(png_p), &err)
                               ? ("Exported PNG: " + png_p)
                               : ("PNG export failed: " + err));
            needs_redraw = true;
        }
        if (std::string csv_p = take_pick(app.export_csv_pick); !csv_p.empty()) {
            std::vector<hb::pdf::BookmarkItem> all_bms = app.custom_bookmarks;
            all_bms.insert(all_bms.end(), app.outline_bookmarks.begin(), app.outline_bookmarks.end());
            app.show_toast(hb::pdf::export_markups_csv(app.markups, fs_path_from_utf8(csv_p), all_bms)
                               ? ("Exported takeoff CSV: " + csv_p)
                               : "Markup CSV export failed.");
            needs_redraw = true;
        }
        if (std::string md_p = take_pick(app.export_md_pick); !md_p.empty()) {
            app.show_toast(hb::pdf::export_markups_markdown(app.markups, app.doc.path().filename().string(), fs_path_from_utf8(md_p))
                               ? ("Exported markups MD: " + md_p)
                               : "Markup Markdown export failed.");
            needs_redraw = true;
        }
        if (std::string ep = take_pick(app.extract_save_pick); !ep.empty() && app.doc.is_open()) {
            std::string err;
            app.show_toast(app.doc.extract_pages(app.extract_range_buf, fs_path_from_utf8(ep), &err)
                               ? ("Extracted pages to " + ep)
                               : ("Extract failed: " + err));
            needs_redraw = true;
        }
        if (std::string mp = take_pick(app.merge_open_pick); !mp.empty() && app.doc.is_open()) {
            app.pending_merge_src = fs_path_from_utf8(mp);
            static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
            std::string def = app.doc.path().stem().string() + "_merged.pdf";
            SDL_ShowSaveFileDialog(on_path_picked, &app.merge_save_pick, window, kPdfFilter, 2, def.c_str());
        }
        if (std::string mo = take_pick(app.merge_save_pick); !mo.empty() && app.doc.is_open() && !app.pending_merge_src.empty()) {
            std::string err;
            app.show_toast(app.doc.merge_with_pdf(app.pending_merge_src, fs_path_from_utf8(mo), &err)
                               ? ("Merged PDF saved: " + mo)
                               : ("Merge failed: " + err));
            app.pending_merge_src.clear();
            needs_redraw = true;
        }

        if (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F1)) {
            app.open_shortcuts = true;
            needs_redraw = true;
        }
        if (!io.WantTextInput && app.doc.is_open()) {
            if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z) && app.undo()) {
                needs_redraw = true;
            } else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y) && app.redo()) {
                needs_redraw = true;
            } else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V) && !app.clip_bitmap.empty()) {
                app.paste_clipboard_at(app.page_w_pts * 0.25f, app.page_h_pts * 0.75f);
                needs_redraw = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_Delete) && app.selected_markup_id != 0) {
                app.erase_markup(app.selected_markup_id);
                needs_redraw = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_Tab) && app.pinned_page >= 0) {
                app.flip_with_pinned();
                needs_redraw = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) {
                app.go_to_page(app.current_page + 1);
                needs_redraw = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) {
                app.go_to_page(app.current_page - 1);
                needs_redraw = true;
            } else if ((ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) &&
                       app.tool == ToolMode::Area && app.area_draft_pts.size() >= 3) {
                hb::pdf::MarkupItem item{};
                item.id = app.next_markup_id++;
                item.page_index = app.current_page;
                item.kind = hb::pdf::MarkupKind::AreaPolygon;
                item.points = app.area_draft_pts;
                item.color_rgba = kPalette[app.color_idx].rgba;
                item.stroke_width = app.stroke_width;
                item.font_size = app.font_size;
                const auto [ap, pp] = hb::pdf::compute_polygon_area_perimeter_pts(item.points);
                item.text = hb::pdf::format_area_perimeter(ap, pp, app.pts_per_unit, app.measure_metric);
                app.markups.push_back(std::move(item));
                app.selected_markup_id = app.markups.back().id;
                app.area_draft_pts.clear();
                app.unsaved_changes = true;
                needs_redraw = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) && !app.area_draft_pts.empty()) {
                app.area_draft_pts.clear();
                needs_redraw = true;
            }
        }

        // Poll for on-disk file changes every ~1.5s without locking the PDF
        if (app.doc.is_open() && ImGui::GetTime() >= app.next_mtime_check_sec) {
            app.next_mtime_check_sec = ImGui::GetTime() + 1.5;
            const bool chg = app.doc.has_changed_on_disk();
            if (chg != app.disk_changed_banner) {
                app.disk_changed_banner = chg;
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
        ImGui::Begin("HazardBytesPdfRoot", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus |
                         ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        // --- Brand Header ---
        {
            const std::string sub = app.doc.is_open()
                                        ? (app.doc.path().filename().string() + (app.unsaved_changes ? "  [Unsaved]" : ""))
                                        : (std::string("v") + hb::kVersion + "  -  Construction-Doc Viewer & Markup");
            hb::ui::draw_brand_header("PDF", sub.c_str(), hb::ui::kAccentPdf, app.portable, app.dark_theme);
        }

        // --- Row 1: File, Navigation, Pin/Split/Diff & Pages ---
        {
            if (ImGui::Button("Open")) {
                static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                SDL_ShowOpenFileDialog(on_path_picked, &app.open_pick, window, kPdfFilter, 2, nullptr, false);
            }
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::BeginDisabled(!app.doc.is_open());
            if (ImGui::Button(app.unsaved_changes ? "Save *" : "Save")) {
                static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                std::string def = app.doc.path().stem().string();
                if (!def.ends_with("_marked")) def += "_marked";
                def += ".pdf";
                SDL_ShowSaveFileDialog(on_path_picked, &app.save_pick, window, kPdfFilter, 2, def.c_str());
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Saves markups as standard PDF annotations, editable here and in other PDF editors");
            }
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::Button("Flatten")) {
                static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                std::string def = app.doc.path().stem().string() + "_submittal_flat.pdf";
                SDL_ShowSaveFileDialog(on_path_picked, &app.save_flat_pick, window, kPdfFilter, 2, def.c_str());
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Submittal Mode: burns all markups permanently into page content");
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::Button("Pages")) app.open_pages_modal = true;
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::Button("PNG")) {
                static constexpr SDL_DialogFileFilter kPngFilter[] = {{"PNG image", "png"}, {"All files", "*"}};
                std::string def = app.doc.path().stem().string() + "_p" + std::to_string(app.current_page + 1) + ".png";
                SDL_ShowSaveFileDialog(on_path_picked, &app.export_png_pick, window, kPngFilter, 2, def.c_str());
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Export current sheet with markups as PNG");
            ImGui::SameLine(0.0f, 4.0f);
            if (app.compare_doc.is_open()) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.58f, 0.24f, 0.62f, 1.0f));
                if (ImGui::Button("Close Cmp")) {
                    app.compare_doc.close();
                    app.clear_caches();
                    app.pinned_page = -1;
                    app.diff_overlay = app.split_view = false;
                }
                ImGui::PopStyleColor();
            } else {
                if (ImGui::Button("Compare...")) {
                    static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                    SDL_ShowOpenFileDialog(on_path_picked, &app.compare_pick, window, kPdfFilter, 2, nullptr, false);
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Open an external Rev A/B PDF for Red/Blue Diff");
            }
            hb::ui::same_line_wrap(76.0f, 4.0f);
            if (ImGui::Button(app.show_sidebar ? "Panel" : "Show Panel")) app.show_sidebar = !app.show_sidebar;
            hb::ui::same_line_wrap(160.0f, 8.0f);
            if (ImGui::Button("<")) app.go_to_page(app.current_page - 1);
            ImGui::SameLine(0.0f, 3.0f);
            ImGui::SetNextItemWidth(44.0f);
            if (ImGui::InputInt("##pg", &app.page_jump_input, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue)) {
                app.go_to_page(app.page_jump_input - 1);
            }
            ImGui::SameLine(0.0f, 3.0f);
            ImGui::TextDisabled("/ %d", app.doc.page_count());
            ImGui::SameLine(0.0f, 3.0f);
            if (ImGui::Button(">")) app.go_to_page(app.current_page + 1);
            ImGui::SameLine(0.0f, 6.0f);

            // Pin / Freeze / Flip / Split / Diff controls
            hb::ui::same_line_wrap(210.0f, 6.0f);
            if (app.pinned_page < 0) {
                if (ImGui::Button("Pin Page")) {
                    app.pinned_page = app.current_page;
                    app.pinned_zoom = app.zoom;
                    app.pinned_pan_x = app.pan_x;
                    app.pinned_pan_y = app.pan_y;
                    app.show_toast("Pinned Page " + std::to_string(app.pinned_page + 1) +
                                   " - navigate to another page to Flip, Split, or Diff.");
                }
            } else {
                char pin_lbl[32];
                std::snprintf(pin_lbl, sizeof(pin_lbl), "Unpin P.%d", app.pinned_page + 1);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.62f, 0.34f, 0.12f, 1.0f));
                if (ImGui::Button(pin_lbl)) {
                    app.pinned_page = -1;
                    app.split_view = false;
                    app.diff_overlay = false;
                }
                ImGui::PopStyleColor();
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::Button("Flip")) app.flip_with_pinned();
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Quickly swap active and pinned pages (Tab key)");
                ImGui::SameLine(0.0f, 4.0f);
                if (app.split_view) {
                    ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
                }
                if (ImGui::Button("Split")) {
                    app.split_view = !app.split_view;
                    if (app.split_view) app.diff_overlay = false;
                    app.request_fit_page = true;
                }
                if (app.split_view) ImGui::PopStyleColor(2);
                ImGui::SameLine(0.0f, 4.0f);
                if (app.diff_overlay) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.22f, 0.26f, 1.0f));
                if (ImGui::Button("Diff")) {
                    app.diff_overlay = !app.diff_overlay;
                    if (app.diff_overlay) app.split_view = false;
                    app.request_fit_page = true;
                }
                if (app.diff_overlay) ImGui::PopStyleColor();
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Red = Pinned sheet only · Blue = Active sheet only");
            }

            hb::ui::same_line_wrap(180.0f, 8.0f);
            if (ImGui::Button("Rot")) { app.rotation = (app.rotation + 1) % 4; app.request_fit_page = true; }
            ImGui::SameLine(0.0f, 3.0f);
            if (ImGui::Button("-")) app.zoom = std::clamp(app.zoom * 0.8f, 0.1f, 6.0f);
            ImGui::SameLine(0.0f, 3.0f);
            ImGui::Text("%d%%", static_cast<int>(std::round(app.zoom * 100.0f)));
            ImGui::SameLine(0.0f, 3.0f);
            if (ImGui::Button("+")) app.zoom = std::clamp(app.zoom * 1.25f, 0.1f, 6.0f);
            ImGui::SameLine(0.0f, 3.0f);
            if (ImGui::Button("Fit")) app.request_fit_page = true;
            if (app.disk_changed_banner) {
                hb::ui::same_line_wrap(90.0f, 8.0f);
                ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
                if (ImGui::Button("Reload")) {
                    const int keep_pg = app.current_page;
                    const float keep_z = app.zoom;
                    const float keep_px = app.pan_x, keep_py = app.pan_y;
                    if (app.reload_file()) {
                        app.go_to_page(keep_pg);
                        app.zoom = keep_z;
                        app.pan_x = keep_px;
                        app.pan_y = keep_py;
                        app.request_fit_page = false;
                    }
                }
                ImGui::PopStyleColor(2);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("File changed on disk - reload while keeping page/zoom/markups");
            }
            ImGui::EndDisabled();
        }

        // --- Row 2: Construction Markup Toolbar ---
        {
            auto tool_btn = [&](const char* label, ToolMode m, const char* tip) {
                const bool active = (app.tool == m);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kAccentPdf);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.08f, 0.12f, 1.0f));
                }
                if (hb::ui::compact_button(label)) app.tool = m;
                if (active) ImGui::PopStyleColor(2);
                if (ImGui::IsItemHovered() && tip != nullptr) ImGui::SetTooltip("%s", tip);
                hb::ui::same_line_wrap(56.0f, 3.0f);
            };

            tool_btn("Pan", ToolMode::Pan, "Drag to pan");
            tool_btn("Select", ToolMode::Select, "Select, move, or resize pasted sections & markups");
            tool_btn("Copy", ToolMode::CopySection, "Drag box to copy a high-DPI section snapshot");
            tool_btn("Copy Txt", ToolMode::CopyText, "Drag box to copy selectable text to clipboard");
            ImGui::BeginDisabled(app.clip_bitmap.empty());
            tool_btn(app.clip_bitmap.empty() ? "Paste" : "Paste *", ToolMode::PasteSection,
                     "Click on any page (or Ctrl+V) to paste copied section");
            ImGui::EndDisabled();
            tool_btn("Text", ToolMode::AddText, "Add editable text box");
            tool_btn("Comment", ToolMode::Comment, "Drop sticky-note comment");
            if (hb::ui::compact_button("Stamp")) ImGui::OpenPopup("QuickStampsPopup");
            if (ImGui::BeginPopup("QuickStampsPopup")) {
                static constexpr const char* kStamps[] = {
                    "FIELD VERIFIED", "REVISED", "FOR REVIEW", "APPROVED", "DO NOT SCALE"
                };
                for (const char* s : kStamps) {
                    if (ImGui::MenuItem(s) && app.doc.is_open()) {
                        hb::pdf::MarkupItem st{};
                        st.id = app.next_markup_id++;
                        st.page_index = app.current_page;
                        st.kind = hb::pdf::MarkupKind::TextBox;
                        st.rect = hb::pdf::PdfRect{app.page_w_pts * 0.35f, app.page_h_pts * 0.72f,
                                                   app.page_w_pts * 0.65f, app.page_h_pts * 0.78f};
                        st.color_rgba = kPalette[app.color_idx].rgba;
                        st.font_size = 18.0f;
                        st.text = s;
                        app.markups.push_back(std::move(st));
                        app.selected_markup_id = app.markups.back().id;
                        app.unsaved_changes = true;
                        app.show_toast(std::string("Placed stamp: ") + s);
                    }
                }
                ImGui::EndPopup();
            }
            ImGui::SameLine(0.0f, 3.0f);
            tool_btn("Highlight", ToolMode::Highlight, "Drag translucent highlight");
            tool_btn("Box", ToolMode::Box, "Draw redline box");
            tool_btn("Cloud", ToolMode::Cloud, "Draw scalloped revision cloud");
            tool_btn("Arrow", ToolMode::Arrow, "Draw callout arrow (hold Shift for 45-deg snap)");
            tool_btn("Callout", ToolMode::Callout, "Drag leader arrow & enter callout note");
            tool_btn("Ink", ToolMode::Freehand, "Freehand redline pen");
            tool_btn("Measure", ToolMode::Measure, "Drag to measure (hold Shift for 45-deg snap)");
            tool_btn("Area", ToolMode::Area, "Click polygon vertices, right-click or Enter to finish Area/Perimeter");
            tool_btn("Count", ToolMode::Count, "Click to drop numbered takeoff count pins (#1, #2...)");
            tool_btn("Calibrate", ToolMode::Calibrate, "Drag across a known dimension to calibrate scale");
            // Row 3: Scale, Sheet Filter, Color Swatches, Stroke/Font Size & Undo/Redo/Del
            ImGui::NewLine();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 2.0f);
            static constexpr const char* kScaleNames[] = {"1/8\"=1'", "1/4\"=1'", "1/2\"=1'", "1\"=10'", "1\"=20'", "1:50", "1:100"};
            static constexpr float kScalePts[] = {9.0f, 18.0f, 36.0f, 7.2f, 3.6f, 56.6929f, 28.3465f};
            static constexpr bool kScaleMetric[] = {false, false, false, false, false, true, true};
            ImGui::SetNextItemWidth(92.0f);
            if (ImGui::Combo("##preset_sc", &app.scale_preset_idx, kScaleNames, 7)) {
                app.pts_per_unit = kScalePts[app.scale_preset_idx];
                app.measure_metric = kScaleMetric[app.scale_preset_idx];
                app.show_toast(std::string("Scale set to ") + kScaleNames[app.scale_preset_idx]);
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Preset architectural / engineering scale");
            ImGui::SameLine(0.0f, 6.0f);
            static constexpr const char* kSheetFilters[] = {"Sheet: Std", "Sheet: Dim", "Blueprint"};
            ImGui::SetNextItemWidth(98.0f);
            ImGui::Combo("##sh_flt", &app.sheet_filter_mode, kSheetFilters, 3);

            hb::ui::same_line_wrap(140.0f, 6.0f);
            ImGui::TextDisabled("|");
            ImGui::SameLine(0.0f, 6.0f);
            for (int ci = 0; ci < static_cast<int>(std::size(kPalette)); ++ci) {
                ImGui::PushID(ci);
                const bool sel = (app.color_idx == ci);
                const ImVec4 col = ImGui::ColorConvertU32ToFloat4(rgba_to_imu32(kPalette[ci].rgba));
                if (ImGui::ColorButton(kPalette[ci].name, col, ImGuiColorEditFlags_NoTooltip, ImVec2(17, 17))) {
                    app.color_idx = ci;
                }
                if (sel) {
                    ImGui::GetWindowDrawList()->AddRect(
                        ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), IM_COL32(255, 255, 255, 255), 2.0f, 0, 2.0f);
                }
                ImGui::PopID();
                ImGui::SameLine(0.0f, 3.0f);
            }

            hb::ui::same_line_wrap(245.0f, 6.0f);
            ImGui::TextDisabled("|");
            ImGui::SameLine(0.0f, 5.0f);
            ImGui::SetNextItemWidth(96.0f); // widened so thumb never overlaps label text
            if (app.tool == ToolMode::AddText) {
                ImGui::SliderFloat("##fs", &app.font_size, 8.0f, 48.0f, "%.0f pt");
            } else {
                ImGui::SliderFloat("##sw", &app.stroke_width, 1.0f, 12.0f, "%.1f px");
            }
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::BeginDisabled(app.undo_stack.empty());
            if (hb::ui::compact_button("Undo")) app.undo();
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 3.0f);
            ImGui::BeginDisabled(app.redo_stack.empty());
            if (hb::ui::compact_button("Redo")) app.redo();
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 3.0f);
            ImGui::BeginDisabled(app.selected_markup_id == 0);
            if (hb::ui::compact_button("Del")) app.erase_markup(app.selected_markup_id);
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 6.0f);
            if (hb::ui::compact_button("Tool Chest")) ImGui::OpenPopup("ToolChestPopup");
            if (ImGui::BeginPopup("ToolChestPopup")) {
                ImGui::TextDisabled("AEC Markup Presets");
                ImGui::Separator();
                for (std::size_t pi = 0; pi < app.tool_chest.size(); ++pi) {
                    const auto& pr = app.tool_chest[pi];
                    ImGui::PushID(static_cast<int>(pi));
                    if (ImGui::Selectable(pr.name.c_str())) {
                        app.tool = static_cast<ToolMode>(pr.tool_mode);
                        app.color_idx = std::clamp(pr.color_idx, 0, static_cast<int>(std::size(kPalette)) - 1);
                        app.stroke_width = pr.stroke_width;
                        app.font_size = pr.font_size;
                        app.show_toast("Preset: " + pr.name);
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::PopID();
                }
                ImGui::Separator();
                ImGui::SetNextItemWidth(160.0f);
                ImGui::InputTextWithHint("##new_preset", "Preset name...", app.new_preset_buf, sizeof(app.new_preset_buf));
                ImGui::SameLine();
                if (hb::ui::compact_button("+ Save") && app.new_preset_buf[0] != '\0') {
                    app.tool_chest.push_back(PdfAppState::ToolPreset{
                        app.new_preset_buf, static_cast<int>(app.tool), app.color_idx, app.stroke_width, app.font_size});
                    app.new_preset_buf[0] = '\0';
                }
                ImGui::EndPopup();
            }
        }
        ImGui::Separator();

        const float status_h = ImGui::GetFrameHeight() + 8.0f;
        const float body_h = std::max(120.0f, ImGui::GetContentRegionAvail().y - status_h);

        // --- Left Sidebar ---
        if (app.show_sidebar) {
            ImGui::BeginChild("Sidebar", ImVec2(308.0f, body_h), true);
            if (ImGui::BeginTabBar("SideTabs")) {
                if (ImGui::BeginTabItem("Bookmarks", nullptr, app.force_side_tab == 0 ? ImGuiTabItemFlags_SetSelected : 0)) {
                    if (app.force_side_tab == 0) app.force_side_tab = -1;
                    ImGui::SetNextItemWidth(-1.0f);
                    ImGui::InputTextWithHint("##bm_title", "Sheet label (optional)...",
                                             app.bookmark_title_buf, sizeof(app.bookmark_title_buf));
                    ImGui::BeginDisabled(!app.doc.is_open());
                    if (ImGui::Button("+ Bookmark Current Page", ImVec2(-1.0f, 0))) {
                        hb::pdf::BookmarkItem bm{};
                        bm.page_index = app.current_page;
                        bm.is_custom = true;
                        bm.title = app.bookmark_title_buf[0] != '\0'
                                       ? std::string(app.bookmark_title_buf)
                                       : ("Page " + std::to_string(app.current_page + 1));
                        app.custom_bookmarks.push_back(std::move(bm));
                        app.bookmark_title_buf[0] = '\0';
                        hb::pdf::save_custom_bookmarks(app.doc.path(), app.custom_bookmarks);
                        app.show_toast("Bookmark saved.");
                    }
                    ImGui::EndDisabled();
                    ImGui::Separator();
                    if (!app.custom_bookmarks.empty()) {
                        ImGui::TextDisabled("My Bookmarks");
                        for (int i = 0; i < static_cast<int>(app.custom_bookmarks.size()); ++i) {
                            const auto& b = app.custom_bookmarks[i];
                            ImGui::PushID(i);
                            if (hb::ui::compact_button("x")) {
                                app.custom_bookmarks.erase(app.custom_bookmarks.begin() + i);
                                hb::pdf::save_custom_bookmarks(app.doc.path(), app.custom_bookmarks);
                                ImGui::PopID();
                                break;
                            }
                            ImGui::SameLine();
                            char lbl[200];
                            std::snprintf(lbl, sizeof(lbl), "P.%d  %s", b.page_index + 1, b.title.c_str());
                            if (ImGui::Selectable(lbl, b.page_index == app.current_page)) app.go_to_page(b.page_index);
                            ImGui::PopID();
                        }
                        ImGui::Separator();
                    }
                    ImGui::TextDisabled("Document Outline");
                    if (app.outline_bookmarks.empty()) {
                        ImGui::TextDisabled("No embedded outline.");
                    } else {
                        for (int i = 0; i < static_cast<int>(app.outline_bookmarks.size()); ++i) {
                            const auto& b = app.outline_bookmarks[i];
                            ImGui::PushID(10000 + i);
                            if (b.depth > 0) ImGui::Indent(static_cast<float>(b.depth) * 12.0f);
                            char lbl[220];
                            std::snprintf(lbl, sizeof(lbl), "%s (P.%d)", b.title.c_str(), b.page_index + 1);
                            if (ImGui::Selectable(lbl, b.page_index == app.current_page)) app.go_to_page(b.page_index);
                            if (b.depth > 0) ImGui::Unindent(static_cast<float>(b.depth) * 12.0f);
                            ImGui::PopID();
                        }
                    }
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Search", nullptr, app.force_side_tab == 1 ? ImGuiTabItemFlags_SetSelected : 0)) {
                    if (app.force_side_tab == 1) app.force_side_tab = -1;
                    ImGui::SetNextItemWidth(-64.0f);
                    const bool enter = ImGui::InputTextWithHint(
                        "##find", "Search text...", app.search_buf, sizeof(app.search_buf),
                        ImGuiInputTextFlags_EnterReturnsTrue);
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!app.doc.is_open());
                    if (ImGui::Button("Find") || enter) app.run_search();
                    ImGui::Checkbox("Match case", &app.search_match_case);
                    if (!app.search_matches.empty()) {
                        ImGui::SameLine();
                        if (hb::ui::compact_button("<")) {
                            app.active_match_idx = (app.active_match_idx - 1 + static_cast<int>(app.search_matches.size())) %
                                                   static_cast<int>(app.search_matches.size());
                            app.go_to_page(app.search_matches[app.active_match_idx].page_index);
                        }
                        ImGui::SameLine();
                        if (hb::ui::compact_button(">")) {
                            app.active_match_idx = (app.active_match_idx + 1) % static_cast<int>(app.search_matches.size());
                            app.go_to_page(app.search_matches[app.active_match_idx].page_index);
                        }
                        ImGui::TextDisabled("%d / %zu matches", app.active_match_idx + 1, app.search_matches.size());
                    }
                    ImGui::EndDisabled();
                    ImGui::Separator();

                    for (int i = 0; i < static_cast<int>(app.search_matches.size()); ++i) {
                        const auto& m = app.search_matches[i];
                        ImGui::PushID(i);
                        char lbl[240];
                        std::snprintf(lbl, sizeof(lbl), "P.%d: %s", m.page_index + 1, m.snippet.c_str());
                        if (ImGui::Selectable(lbl, i == app.active_match_idx)) {
                            app.active_match_idx = i;
                            app.go_to_page(m.page_index);
                        }
                        if (ImGui::IsItemHovered()) {
                            ImGui::BeginTooltip();
                            ImGui::PushTextWrapPos(320.0f);
                            ImGui::TextUnformatted(lbl);
                            ImGui::PopTextWrapPos();
                            ImGui::EndTooltip();
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Markups", nullptr, app.force_side_tab == 2 ? ImGuiTabItemFlags_SetSelected : 0)) {
                    if (app.force_side_tab == 2) app.force_side_tab = -1;
                    ImGui::SetNextItemWidth(-1.0f);
                    ImGui::InputTextWithHint("##mk_filter", "Filter markups...", app.markup_filter_buf, sizeof(app.markup_filter_buf));
                    ImGui::BeginDisabled(app.markups.empty());
                    if (hb::ui::compact_button("Export CSV")) {
                        static constexpr SDL_DialogFileFilter kCsv[] = {{"CSV files", "csv"}, {"All files", "*"}};
                        std::string def = (app.doc.is_open() ? app.doc.path().stem().string() : std::string("doc")) + "_markups.csv";
                        SDL_ShowSaveFileDialog(on_path_picked, &app.export_csv_pick, window, kCsv, 2, def.c_str());
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    if (hb::ui::compact_button("Export MD")) {
                        static constexpr SDL_DialogFileFilter kMd[] = {{"Markdown", "md"}, {"All files", "*"}};
                        std::string def = (app.doc.is_open() ? app.doc.path().stem().string() : std::string("doc")) + "_markups.md";
                        SDL_ShowSaveFileDialog(on_path_picked, &app.export_md_pick, window, kMd, 2, def.c_str());
                    }
                    ImGui::EndDisabled();

                    int count_total = 0;
                    for (const auto& m : app.markups) if (m.kind == hb::pdf::MarkupKind::CountPin) ++count_total;
                    if (count_total > 0) {
                        ImGui::SameLine(0.0f, 8.0f);
                        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "Pins: %d", count_total);
                    }
                    ImGui::Separator();

                    auto icase_contains = [](std::string_view hay, std::string_view ndl) {
                        if (ndl.empty()) return true;
                        auto it = std::search(hay.begin(), hay.end(), ndl.begin(), ndl.end(),
                                              [](char a, char b) {
                                                  return std::tolower(static_cast<unsigned char>(a)) ==
                                                         std::tolower(static_cast<unsigned char>(b));
                                              });
                        return it != hay.end();
                    };

                    if (app.markups.empty()) {
                        ImGui::TextDisabled("No markups yet.");
                    } else {
                        for (const auto& m : app.markups) {
                            char lbl[220];
                            const std::string preview = m.text.empty() ? std::string() : (" - " + m.text);
                            std::snprintf(lbl, sizeof(lbl), "P.%d [%s]%s",
                                          m.page_index + 1, hb::pdf::markup_kind_name(m.kind), preview.c_str());
                            if (!icase_contains(lbl, app.markup_filter_buf)) continue;
                            ImGui::PushID(static_cast<int>(m.id));
                            if (ImGui::Selectable(lbl, m.id == app.selected_markup_id)) {
                                app.go_to_page(m.page_index);
                                app.selected_markup_id = m.id;
                            }
                            ImGui::PopID();
                        }
                    }
                    if (auto* sel = app.find_markup(app.selected_markup_id)) {
                        ImGui::Separator();
                        ImGui::Text("Selected: %s (P.%d)", hb::pdf::markup_kind_name(sel->kind), sel->page_index + 1);
                        if (sel->kind == hb::pdf::MarkupKind::TextBox || sel->kind == hb::pdf::MarkupKind::CommentNote) {
                            char buf[1024]{};
                            std::snprintf(buf, sizeof(buf), "%s", sel->text.c_str());
                            if (ImGui::InputTextMultiline("##sel_txt", buf, sizeof(buf), ImVec2(-1.0f, 80.0f))) {
                                sel->text = buf;
                                app.unsaved_changes = true;
                            }
                        }
                        if (hb::ui::compact_button("Delete Markup")) app.erase_markup(sel->id);
                    }
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Thumbs")) {
                    if (!app.doc.is_open()) {
                        ImGui::TextDisabled("Open a PDF to view page thumbnails.");
                    } else {
                        const int total = app.doc.page_count();
                        const int show_max = std::min(total, 60);
                        for (int pi = 0; pi < show_max; ++pi) {
                            auto it = app.thumb_textures.find(pi);
                            if (it == app.thumb_textures.end()) {
                                float pw = 612.0f, ph = 792.0f;
                                app.doc.page_size_pts(pi, pw, ph);
                                const float sc = std::clamp(160.0f / std::max(1.0f, pw), 0.08f, 0.5f);
                                const auto bmp = app.doc.render_page(pi, sc, 0);
                                SDL_Texture* tx = bmp.empty() ? nullptr : create_texture_from_bitmap(renderer, bmp);
                                it = app.thumb_textures.emplace(pi, tx).first;
                            }
                            ImGui::PushID(4000 + pi);
                            const bool is_cur = (pi == app.current_page);
                            if (it->second) {
                                float tw = 0.0f, th = 0.0f;
                                SDL_GetTextureSize(it->second, &tw, &th);
                                const float draw_w = std::min(210.0f, std::max(80.0f, ImGui::GetContentRegionAvail().x - 12.0f));
                                const float draw_h = (tw > 0.0f) ? (th * draw_w / tw) : 120.0f;
                                if (is_cur) ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                                if (ImGui::ImageButton("##th", (ImTextureID)(uintptr_t)it->second, ImVec2(draw_w, draw_h))) {
                                    app.go_to_page(pi);
                                }
                                if (is_cur) ImGui::PopStyleColor();
                            }
                            ImGui::TextColored(is_cur ? hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme)
                                                      : hb::ui::muted_fg(app.dark_theme),
                                               "Page %d%s", pi + 1, is_cur ? " (current)" : "");
                            ImGui::Spacing();
                            ImGui::PopID();
                        }
                        if (total > show_max) ImGui::TextDisabled("Showing first %d of %d pages.", show_max, total);
                    }
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
            ImGui::EndChild();
            ImGui::SameLine();
        }

        // --- Main Viewport Area (Single / Split / Visual Diff) ---
        const float area_w = ImGui::GetContentRegionAvail().x;
        const bool show_split = app.doc.is_open() && app.split_view && app.pinned_page >= 0;
        const bool show_diff = app.doc.is_open() && app.diff_overlay && app.pinned_page >= 0;
        const float active_pane_w = show_split ? (area_w * 0.5f - 4.0f) : area_w;

        // Left Split Pane: Pinned / External Compare Sheet
        const hb::pdf::PdfDocument& ref_doc = app.compare_doc.is_open() ? app.compare_doc : app.doc;
        const int ref_page = app.compare_doc.is_open()
                                 ? std::min(app.current_page, std::max(0, app.compare_doc.page_count() - 1))
                                 : app.pinned_page;
        if (show_split) {
            ImGui::BeginChild("PinnedPane", ImVec2(active_pane_w, body_h), true,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            if (app.compare_doc.is_open()) {
                ImGui::TextColored(ImVec4(0.95f, 0.56f, 0.98f, 1.0f), "COMPARE: %s P.%d",
                                   app.compare_doc.path().filename().string().c_str(), ref_page + 1);
            } else {
                ImGui::TextColored(ImVec4(0.98f, 0.72f, 0.25f, 1.0f), "PINNED: Page %d", ref_page + 1);
            }
            ImGui::SameLine();
            ImGui::Checkbox("Sync Pan/Zoom", &app.sync_split_pan);

            const ImVec2 p_cpos = ImGui::GetCursorScreenPos();
            const ImVec2 p_csz = ImGui::GetContentRegionAvail();
            ref_doc.page_size_pts(ref_page, app.pinned_w_pts, app.pinned_h_pts);
            const float pdw = (app.rotation == 1 || app.rotation == 3) ? app.pinned_h_pts : app.pinned_w_pts;
            const float pdh = (app.rotation == 1 || app.rotation == 3) ? app.pinned_w_pts : app.pinned_h_pts;

            if (app.request_fit_page && pdw > 0 && pdh > 0) {
                app.pinned_zoom = std::clamp(std::min((p_csz.x - 24.0f) / pdw, (p_csz.y - 24.0f) / pdh), 0.1f, 6.0f);
                app.pinned_pan_x = std::max(8.0f, (p_csz.x - pdw * app.pinned_zoom) * 0.5f);
                app.pinned_pan_y = std::max(8.0f, (p_csz.y - pdh * app.pinned_zoom) * 0.5f);
            }
            const float uzoom = app.sync_split_pan ? app.zoom : app.pinned_zoom;
            const float upx = app.sync_split_pan ? app.pan_x : app.pinned_pan_x;
            const float upy = app.sync_split_pan ? app.pan_y : app.pinned_pan_y;
            const int pzb = static_cast<int>(std::round(uzoom * 100.0f));

            if (app.pinned_tex == nullptr || app.p_cached_page != ref_page ||
                app.p_cached_rot != app.rotation || std::abs(app.p_cached_zoom_bucket - pzb) >= 10) {
                if (app.pinned_tex != nullptr) SDL_DestroyTexture(app.pinned_tex);
                app.pinned_tex = create_texture_from_bitmap(renderer, ref_doc.render_page(ref_page, uzoom, app.rotation));
                app.p_cached_page = ref_page;
                app.p_cached_rot = app.rotation;
                app.p_cached_zoom_bucket = pzb;
            }

            const ImVec2 po(p_cpos.x + upx, p_cpos.y + upy);
            const ImVec2 pe(po.x + pdw * uzoom, po.y + pdh * uzoom);
            ImDrawList* pdl = ImGui::GetWindowDrawList();
            if (app.pinned_tex != nullptr) {
                pdl->AddImage(reinterpret_cast<ImTextureID>(app.pinned_tex), po, pe);
            }
            pdl->AddRect(po, pe, IM_COL32(245, 158, 11, 200), 0.0f, 0, 2.0f);
            if (!app.compare_doc.is_open()) {
                for (const auto& m : app.markups) {
                    if (m.page_index == ref_page) {
                        draw_markup_on_canvas(app, renderer, pdl, m, false, app.pinned_w_pts, app.pinned_h_pts, po, uzoom, app.rotation);
                    }
                }
            }
            ImGui::EndChild();
            ImGui::SameLine();
        }

        // Right / Main Active Pane
        ImGui::BeginChild("PdfCanvas", ImVec2(0.0f, body_h), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        {
            if (show_split) {
                ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "ACTIVE: Page %d", app.current_page + 1);
            } else if (show_diff) {
                ImGui::TextColored(ImVec4(0.95f, 0.36f, 0.34f, 1.0f), "RED = Pinned P.%d only", app.pinned_page + 1);
                ImGui::SameLine();
                ImGui::TextDisabled("·");
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.35f, 0.62f, 0.98f, 1.0f), "BLUE = Active P.%d only", app.current_page + 1);
                ImGui::SameLine();
                ImGui::TextDisabled("· Gray = Unchanged");
            }

            const ImVec2 canvas_pos = ImGui::GetCursorScreenPos();
            const ImVec2 canvas_sz = ImGui::GetContentRegionAvail();

            if (!app.doc.is_open()) {
                ImGui::SetCursorPos(ImVec2(24.0f, 24.0f));
                ImGui::TextDisabled("Open a PDF (or drag & drop one onto this window) to view, compare, search, bookmark, copy/paste sections, measure, and mark up.");
            } else {
                app.doc.page_size_pts(app.current_page, app.page_w_pts, app.page_h_pts);
                const float disp_w_pts = (app.rotation == 1 || app.rotation == 3) ? app.page_h_pts : app.page_w_pts;
                const float disp_h_pts = (app.rotation == 1 || app.rotation == 3) ? app.page_w_pts : app.page_h_pts;

                if (app.request_fit_page && disp_w_pts > 0.0f && disp_h_pts > 0.0f) {
                    app.zoom = std::clamp(std::min((canvas_sz.x - 28.0f) / disp_w_pts, (canvas_sz.y - 28.0f) / disp_h_pts), 0.1f, 6.0f);
                    app.pan_x = std::max(10.0f, (canvas_sz.x - disp_w_pts * app.zoom) * 0.5f);
                    app.pan_y = std::max(10.0f, (canvas_sz.y - disp_h_pts * app.zoom) * 0.5f);
                    app.request_fit_page = false;
                }

                const int zoom_bucket = static_cast<int>(std::round(app.zoom * 100.0f));
                SDL_Texture* active_tex = nullptr;
                if (show_diff) {
                    if (app.diff_tex == nullptr || app.d_cached_a != app.pinned_page ||
                        app.d_cached_b != app.current_page || app.d_cached_rot != app.rotation ||
                        std::abs(app.d_cached_zoom_bucket - zoom_bucket) >= 10) {
                        if (app.diff_tex != nullptr) SDL_DestroyTexture(app.diff_tex);
                        const auto ba = ref_doc.render_page(ref_page, app.zoom, app.rotation);
                        const auto bb = app.doc.render_page(app.current_page, app.zoom, app.rotation);
                        app.diff_tex = create_texture_from_bitmap(renderer, hb::pdf::compute_visual_diff(ba, bb));
                        app.d_cached_a = app.pinned_page;
                        app.d_cached_b = app.current_page;
                        app.d_cached_rot = app.rotation;
                        app.d_cached_zoom_bucket = zoom_bucket;
                    }
                    active_tex = app.diff_tex;
                } else {
                    if (app.page_tex == nullptr || app.cached_page != app.current_page ||
                        app.cached_rot != app.rotation || std::abs(app.cached_zoom_bucket - zoom_bucket) >= 10) {
                        if (app.page_tex != nullptr) SDL_DestroyTexture(app.page_tex);
                        hb::pdf::PageBitmap ready_bmp;
                        {
                            std::lock_guard<std::mutex> lock(app.prefetch_mutex);
                            if (app.prefetch_page == app.current_page && app.prefetch_rot == app.rotation &&
                                std::abs(app.prefetch_bucket - zoom_bucket) < 10 && !app.prefetch_bmp.empty()) {
                                ready_bmp = std::move(app.prefetch_bmp);
                                app.prefetch_page = -1;
                            }
                        }
                        if (ready_bmp.empty()) {
                            ready_bmp = app.doc.render_page(app.current_page, app.zoom, app.rotation);
                        }
                        app.page_tex = create_texture_from_bitmap(renderer, ready_bmp);
                        app.cached_page = app.current_page;
                        app.cached_rot = app.rotation;
                        app.cached_zoom_bucket = zoom_bucket;
                        if (screenshot_path.empty() && app.current_page + 1 < app.doc.page_count()) {
                            app.kick_prefetch(app.current_page + 1, app.zoom, app.rotation);
                        }
                    }
                    active_tex = app.page_tex;
                }

                ImGui::InvisibleButton("##canvas_hit", canvas_sz,
                                       ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
                const bool canvas_hovered = ImGui::IsItemHovered();

                if (canvas_hovered && io.MouseWheel != 0.0f) {
                    const float old_zoom = app.zoom;
                    const float factor = io.MouseWheel > 0.0f ? 1.15f : (1.0f / 1.15f);
                    app.zoom = std::clamp(app.zoom * factor, 0.1f, 6.0f);
                    const float ratio = app.zoom / old_zoom;
                    const float mx = io.MousePos.x - canvas_pos.x;
                    const float my = io.MousePos.y - canvas_pos.y;
                    app.pan_x = mx - (mx - app.pan_x) * ratio;
                    app.pan_y = my - (my - app.pan_y) * ratio;
                }

                const ImVec2 page_origin(canvas_pos.x + app.pan_x, canvas_pos.y + app.pan_y);
                const ImVec2 page_end(page_origin.x + disp_w_pts * app.zoom, page_origin.y + disp_h_pts * app.zoom);
                ImDrawList* dl = ImGui::GetWindowDrawList();

                dl->AddRectFilled(ImVec2(page_origin.x + 4, page_origin.y + 4),
                                  ImVec2(page_end.x + 4, page_end.y + 4), IM_COL32(0, 0, 0, 80));
                if (active_tex != nullptr) {
                    const ImU32 tint = (app.sheet_filter_mode == 1) ? IM_COL32(205, 198, 182, 255)
                                     : (app.sheet_filter_mode == 2) ? IM_COL32(110, 175, 240, 255)
                                                                    : IM_COL32(255, 255, 255, 255);
                    dl->AddImage(reinterpret_cast<ImTextureID>(active_tex), page_origin, page_end,
                                 ImVec2(0, 0), ImVec2(1, 1), tint);
                } else {
                    dl->AddRectFilled(page_origin, page_end, IM_COL32(255, 255, 255, 255));
                }
                dl->AddRect(page_origin, page_end, IM_COL32(90, 100, 115, 180));

                if (!show_diff) {
                    for (int mi = 0; mi < static_cast<int>(app.search_matches.size()); ++mi) {
                        const auto& m = app.search_matches[mi];
                        if (m.page_index != app.current_page) continue;
                        const bool is_act = (mi == app.active_match_idx);
                        for (const auto& box : m.boxes) {
                            const ImVec2 p0 = pdf_to_screen(box.left, box.top, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                            const ImVec2 p1 = pdf_to_screen(box.right, box.bottom, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                            const ImVec2 mn(std::min(p0.x, p1.x), std::min(p0.y, p1.y));
                            const ImVec2 mx(std::max(p0.x, p1.x), std::max(p0.y, p1.y));
                            dl->AddRectFilled(mn, mx, is_act ? IM_COL32(255, 140, 0, 120) : IM_COL32(250, 204, 21, 95));
                            if (is_act) dl->AddRect(mn, mx, IM_COL32(234, 88, 12, 240), 0.0f, 0, 2.0f);
                        }
                    }

                    for (const auto& m : app.markups) {
                        if (m.page_index == app.current_page) {
                            draw_markup_on_canvas(app, renderer, dl, m, m.id == app.selected_markup_id,
                                                  app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        }
                    }
                    if (app.dragging_create && (app.tool == ToolMode::CopySection || app.tool == ToolMode::CopyText)) {
                        const hb::pdf::PdfRect nr = app.active_draft.rect.normalized();
                        const ImVec2 p0 = pdf_to_screen(nr.left, nr.top, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        const ImVec2 p1 = pdf_to_screen(nr.right, nr.bottom, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        dl->AddRectFilled(ImVec2(std::min(p0.x, p1.x), std::min(p0.y, p1.y)),
                                          ImVec2(std::max(p0.x, p1.x), std::max(p0.y, p1.y)),
                                          IM_COL32(59, 130, 246, 40));
                        dl->AddRect(ImVec2(std::min(p0.x, p1.x), std::min(p0.y, p1.y)),
                                    ImVec2(std::max(p0.x, p1.x), std::max(p0.y, p1.y)),
                                    IM_COL32(37, 99, 235, 255), 0.0f, 0, 2.0f);
                    } else if (app.dragging_create) {
                        draw_markup_on_canvas(app, renderer, dl, app.active_draft, false,
                                              app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                    }
                    // Live rubber-band preview for Area polygon vertices
                    if (!app.area_draft_pts.empty()) {
                        const ImU32 acol = rgba_to_imu32(kPalette[app.color_idx].rgba);
                        for (std::size_t i = 1; i < app.area_draft_pts.size(); ++i) {
                            const ImVec2 a = pdf_to_screen(app.area_draft_pts[i - 1].first, app.area_draft_pts[i - 1].second,
                                                           app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                            const ImVec2 b = pdf_to_screen(app.area_draft_pts[i].first, app.area_draft_pts[i].second,
                                                           app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                            dl->AddLine(a, b, acol, 2.0f);
                        }
                        const ImVec2 last = pdf_to_screen(app.area_draft_pts.back().first, app.area_draft_pts.back().second,
                                                          app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        dl->AddLine(last, io.MousePos, acol, 1.5f);
                        for (const auto& [px, py] : app.area_draft_pts) {
                            dl->AddCircleFilled(pdf_to_screen(px, py, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation),
                                                3.5f, acol);
                        }
                    }
                }

                // Pointer interactions
                const auto [pdf_x, pdf_y] = screen_to_pdf(io.MousePos, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                if (canvas_hovered && app.tool == ToolMode::Area && ImGui::IsMouseClicked(ImGuiMouseButton_Right) &&
                    app.area_draft_pts.size() >= 3) {
                    hb::pdf::MarkupItem item{};
                    item.id = app.next_markup_id++;
                    item.page_index = app.current_page;
                    item.kind = hb::pdf::MarkupKind::AreaPolygon;
                    item.points = app.area_draft_pts;
                    item.color_rgba = kPalette[app.color_idx].rgba;
                    item.stroke_width = app.stroke_width;
                    item.font_size = app.font_size;
                    const auto [ap, pp] = hb::pdf::compute_polygon_area_perimeter_pts(item.points);
                    item.text = hb::pdf::format_area_perimeter(ap, pp, app.pts_per_unit, app.measure_metric);
                    app.markups.push_back(std::move(item));
                    app.selected_markup_id = app.markups.back().id;
                    app.area_draft_pts.clear();
                    app.unsaved_changes = true;
                }
                if (canvas_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Middle)) app.dragging_pan = true;
                if (app.dragging_pan) {
                    app.pan_x += io.MouseDelta.x;
                    app.pan_y += io.MouseDelta.y;
                    if (!ImGui::IsMouseDown(ImGuiMouseButton_Middle) &&
                        !(app.tool == ToolMode::Pan && ImGui::IsMouseDown(ImGuiMouseButton_Left))) {
                        app.dragging_pan = false;
                    }
                }

                if (canvas_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    if (app.tool == ToolMode::Pan || show_diff) {
                        app.dragging_pan = true;
                    } else if (app.tool == ToolMode::Area) {
                        app.area_draft_pts.emplace_back(pdf_x, pdf_y);
                        app.show_toast("Area point added (" + std::to_string(app.area_draft_pts.size()) +
                                       ") - right-click or Enter to close polygon, Esc to cancel.", 3.0);
                    } else if (app.tool == ToolMode::Count) {
                        hb::pdf::MarkupItem pin{};
                        pin.id = app.next_markup_id++;
                        pin.page_index = app.current_page;
                        pin.kind = hb::pdf::MarkupKind::CountPin;
                        pin.rect = hb::pdf::PdfRect{pdf_x - 11.0f, pdf_y - 11.0f, pdf_x + 11.0f, pdf_y + 11.0f};
                        pin.color_rgba = kPalette[app.color_idx].rgba;
                        pin.text = std::to_string(app.next_count_num++);
                        app.markups.push_back(std::move(pin));
                        app.selected_markup_id = app.markups.back().id;
                        app.unsaved_changes = true;
                    } else if (app.tool == ToolMode::PasteSection) {
                        app.paste_clipboard_at(pdf_x, pdf_y);
                    } else if (app.tool == ToolMode::AddText || app.tool == ToolMode::Comment) {
                        hb::pdf::MarkupItem item{};
                        item.id = app.next_markup_id++;
                        item.page_index = app.current_page;
                        item.kind = (app.tool == ToolMode::AddText)
                                        ? hb::pdf::MarkupKind::TextBox
                                        : hb::pdf::MarkupKind::CommentNote;
                        item.rect = hb::pdf::PdfRect{pdf_x, pdf_y - 24.0f, pdf_x + 160.0f, pdf_y};
                        item.color_rgba = kPalette[app.color_idx].rgba;
                        item.font_size = app.font_size;
                        app.markups.push_back(item);
                        app.selected_markup_id = item.id;
                        app.edit_markup_id = item.id;
                        app.edit_buf[0] = '\0';
                        app.open_text_editor = true;
                        app.unsaved_changes = true;
                    } else if (app.tool == ToolMode::Select) {
                        app.selected_markup_id = 0;
                        app.dragging_move = app.dragging_resize = false;
                        for (auto it = app.markups.rbegin(); it != app.markups.rend(); ++it) {
                            if (it->page_index != app.current_page) continue;
                            const hb::pdf::PdfRect nr = it->rect.normalized();
                            const ImVec2 br = pdf_to_screen(nr.right, nr.bottom, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                            if ((it->kind == hb::pdf::MarkupKind::StampPaste ||
                                 it->kind == hb::pdf::MarkupKind::BoxRect ||
                                 it->kind == hb::pdf::MarkupKind::RevisionCloud ||
                                 it->kind == hb::pdf::MarkupKind::Highlight) &&
                                std::hypot(io.MousePos.x - br.x, io.MousePos.y - br.y) <= 10.0f) {
                                app.selected_markup_id = it->id;
                                app.dragging_resize = true;
                                app.drag_orig_rect = nr;
                                app.drag_start_px = pdf_x;
                                app.drag_start_py = pdf_y;
                                break;
                            }
                            if (nr.contains(pdf_x, pdf_y)) {
                                app.selected_markup_id = it->id;
                                app.dragging_move = true;
                                app.drag_orig_rect = nr;
                                app.drag_start_px = pdf_x;
                                app.drag_start_py = pdf_y;
                                break;
                            }
                        }
                    } else {
                        app.dragging_create = true;
                        app.active_draft = {};
                        app.active_draft.page_index = app.current_page;
                        app.active_draft.color_rgba = kPalette[app.color_idx].rgba;
                        app.active_draft.stroke_width = app.stroke_width;
                        app.active_draft.font_size = app.font_size;
                        app.active_draft.rect = hb::pdf::PdfRect{pdf_x, pdf_y, pdf_x, pdf_y};
                        switch (app.tool) {
                            case ToolMode::Highlight: app.active_draft.kind = hb::pdf::MarkupKind::Highlight; break;
                            case ToolMode::Box: app.active_draft.kind = hb::pdf::MarkupKind::BoxRect; break;
                            case ToolMode::Cloud: app.active_draft.kind = hb::pdf::MarkupKind::RevisionCloud; break;
                            case ToolMode::Arrow: app.active_draft.kind = hb::pdf::MarkupKind::Arrow; break;
                            case ToolMode::Callout: app.active_draft.kind = hb::pdf::MarkupKind::Callout; break;
                            case ToolMode::Measure:
                            case ToolMode::Calibrate: app.active_draft.kind = hb::pdf::MarkupKind::MeasureLine; break;
                            case ToolMode::Freehand:
                                app.active_draft.kind = hb::pdf::MarkupKind::Freehand;
                                app.active_draft.points.emplace_back(pdf_x, pdf_y);
                                break;
                            default: break;
                        }
                    }
                }

                if (app.dragging_move && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    if (auto* sel = app.find_markup(app.selected_markup_id)) {
                        const float dx = pdf_x - app.drag_start_px, dy = pdf_y - app.drag_start_py;
                        sel->rect = hb::pdf::PdfRect{app.drag_orig_rect.left + dx, app.drag_orig_rect.bottom + dy,
                                                     app.drag_orig_rect.right + dx, app.drag_orig_rect.top + dy};
                        app.unsaved_changes = true;
                    }
                } else if (app.dragging_move) app.dragging_move = false;

                if (app.dragging_resize && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    if (auto* sel = app.find_markup(app.selected_markup_id)) {
                        sel->rect = hb::pdf::PdfRect{app.drag_orig_rect.left, std::min(app.drag_orig_rect.top - 8.0f, pdf_y),
                                                     std::max(app.drag_orig_rect.left + 8.0f, pdf_x), app.drag_orig_rect.top};
                        app.unsaved_changes = true;
                    }
                } else if (app.dragging_resize) app.dragging_resize = false;

                if (app.dragging_create) {
                    float sx = pdf_x, sy = pdf_y;
                    if (io.KeyShift && (app.tool == ToolMode::Measure || app.tool == ToolMode::Arrow ||
                                        app.tool == ToolMode::Callout || app.tool == ToolMode::Calibrate)) {
                        std::tie(sx, sy) = hb::pdf::snap_point_ortho(app.active_draft.rect.left, app.active_draft.rect.bottom, pdf_x, pdf_y);
                    }
                    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                        app.active_draft.rect.right = sx;
                        app.active_draft.rect.top = sy;
                        if (app.tool == ToolMode::Measure) {
                            const float d = std::hypot(sx - app.active_draft.rect.left, sy - app.active_draft.rect.bottom);
                            app.active_draft.text = hb::pdf::format_measurement(d, app.pts_per_unit, app.measure_metric);
                        } else if (app.tool == ToolMode::Calibrate) {
                            app.active_draft.text = "Known Length";
                        } else if (app.tool == ToolMode::Freehand) {
                            if (app.active_draft.points.empty() ||
                                std::hypot(pdf_x - app.active_draft.points.back().first,
                                           pdf_y - app.active_draft.points.back().second) > 1.5f) {
                                app.active_draft.points.emplace_back(pdf_x, pdf_y);
                            }
                        }
                    } else {
                        app.dragging_create = false;
                        const hb::pdf::PdfRect nr = app.active_draft.rect.normalized();
                        const float seg_len = std::hypot(app.active_draft.rect.right - app.active_draft.rect.left,
                                                         app.active_draft.rect.top - app.active_draft.rect.bottom);
                        if (app.tool == ToolMode::Callout && seg_len >= 4.0f) {
                            app.push_undo();
                            app.active_draft.id = app.next_markup_id++;
                            app.markups.push_back(std::move(app.active_draft));
                            app.selected_markup_id = app.markups.back().id;
                            app.edit_markup_id = app.selected_markup_id;
                            app.edit_buf[0] = '\0';
                            app.open_text_editor = true;
                            app.unsaved_changes = true;
                        } else if (app.tool == ToolMode::CopySection && nr.width() >= 4.0f && nr.height() >= 4.0f) {
                            app.clip_bitmap = app.doc.copy_region(app.current_page, nr, 2.5f);
                            app.clip_w_pts = nr.width();
                            app.clip_h_pts = nr.height();
                            app.tool = ToolMode::PasteSection;
                            app.show_toast("Section copied! Click anywhere (same or another page) to paste.");
                        } else if (app.tool == ToolMode::CopyText && nr.width() >= 4.0f && nr.height() >= 4.0f) {
                            const std::string txt = app.doc.extract_text_in_rect(app.current_page, nr);
                            if (!txt.empty()) {
                                ImGui::SetClipboardText(txt.c_str());
                                app.show_toast("Copied text: " + txt.substr(0, 60));
                            } else {
                                app.show_toast("No text found in selected region.");
                            }
                        } else if (app.tool == ToolMode::Calibrate && seg_len >= 4.0f) {
                            app.pending_cal_dist_pts = seg_len;
                            app.open_cal_modal = true;
                        } else if (app.tool == ToolMode::Freehand && app.active_draft.points.size() >= 2) {
                            app.active_draft.id = app.next_markup_id++;
                            app.markups.push_back(std::move(app.active_draft));
                            app.selected_markup_id = app.markups.back().id;
                            app.unsaved_changes = true;
                        } else if (seg_len >= 2.0f || nr.width() >= 2.0f || nr.height() >= 2.0f) {
                            app.active_draft.id = app.next_markup_id++;
                            app.markups.push_back(std::move(app.active_draft));
                            app.selected_markup_id = app.markups.back().id;
                            app.unsaved_changes = true;
                        }
                    }
                }
            }
        }
        ImGui::EndChild();

        // Scale Calibration modal
        if (app.open_cal_modal) {
            ImGui::OpenPopup("CalibrateScale");
            app.open_cal_modal = false;
        }
        if (ImGui::BeginPopupModal("CalibrateScale", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Enter the real-world length of the line you drew (%.1f pts):", app.pending_cal_dist_pts);
            ImGui::SetNextItemWidth(120.0f);
            ImGui::InputFloat("##cal_val", &app.cal_input_value, 1.0f, 5.0f, "%.2f");
            ImGui::SameLine();
            ImGui::Checkbox("Metric (meters)", &app.measure_metric);
            if (ImGui::Button("Apply Scale", ImVec2(120, 0))) {
                if (app.cal_input_value > 0.01f && app.pending_cal_dist_pts > 1.0f) {
                    app.pts_per_unit = app.pending_cal_dist_pts / app.cal_input_value;
                    app.tool = ToolMode::Measure;
                    app.show_toast("Scale calibrated! Ready to measure.");
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        // Page Organizer modal (Extract / Merge)
        if (app.open_pages_modal) {
            ImGui::OpenPopup("PageOrganizer");
            app.open_pages_modal = false;
        }
        if (ImGui::BeginPopupModal("PageOrganizer", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Current document: %d page%s", app.doc.page_count(), app.doc.page_count() == 1 ? "" : "s");
            ImGui::Separator();
            ImGui::TextUnformatted("Extract sheet range (e.g. \"1\" or \"1,3-5\"):");
            ImGui::SetNextItemWidth(220.0f);
            ImGui::InputText("##range", app.extract_range_buf, sizeof(app.extract_range_buf));
            if (ImGui::Button("Extract to PDF...")) {
                static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                std::string def = app.doc.path().stem().string() + "_extracted.pdf";
                SDL_ShowSaveFileDialog(on_path_picked, &app.extract_save_pick, window, kPdfFilter, 2, def.c_str());
            }
            ImGui::Separator();
            if (ImGui::Button("Merge Another PDF...")) {
                static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                SDL_ShowOpenFileDialog(on_path_picked, &app.merge_open_pick, window, kPdfFilter, 2, nullptr, false);
            }
            ImGui::SameLine();
            if (ImGui::Button("Close", ImVec2(90, 0))) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }

        // Text / Comment input modal
        if (app.open_text_editor) {
            ImGui::OpenPopup("EditMarkupText");
            app.open_text_editor = false;
        }
        if (ImGui::BeginPopupModal("EditMarkupText", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            auto* m = app.find_markup(app.edit_markup_id);
            ImGui::Text("%s", (m && m->kind == hb::pdf::MarkupKind::CommentNote)
                                  ? "Enter comment / note:" : "Enter text to place on page:");
            ImGui::InputTextMultiline("##txt_in", app.edit_buf, sizeof(app.edit_buf), ImVec2(380.0f, 110.0f));
            if (ImGui::Button("Apply", ImVec2(100, 0))) {
                if (m != nullptr) {
                    m->text = app.edit_buf;
                    if (m->text.empty()) app.erase_markup(m->id);
                    else app.unsaved_changes = true;
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0))) {
                if (m != nullptr && m->text.empty()) app.erase_markup(m->id);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        static constexpr hb::ui::ShortcutEntry kPdfKeys[] = {
            {"Ctrl+Z / Ctrl+Y", "Undo / Redo markups"},
            {"Ctrl+V", "Paste copied section snapshot"},
            {"Shift + Drag", "Snap Measure / Arrow / Callout to 45 deg"},
            {"Tab", "Flip between active and pinned sheet"},
            {"PageUp / PageDown", "Previous / Next sheet"},
            {"Enter / Esc", "Finish / Cancel Area polygon"},
            {"Delete", "Delete selected markup"},
            {"F1", "Show keyboard shortcuts"},
        };
        hb::ui::draw_shortcuts_modal(app.open_shortcuts, "HazardBytes PDF", kPdfKeys, std::size(kPdfKeys));

        // Status bar
        ImGui::Separator();
        if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
        if (!app.toast_msg.empty() && ImGui::GetTime() < app.toast_until) {
            ImGui::TextColored(hb::ui::accent_fg(hb::ui::kAccentPdf, app.dark_theme), "%s", app.toast_msg.c_str());
        } else if (app.doc.is_open()) {
            ImGui::Text("%s  ·  %.1f x %.1f in  ·  Scale: %.1f pts/%s  ·  %zu markup%s%s",
                        app.doc.path().filename().string().c_str(),
                        app.page_w_pts / 72.0f, app.page_h_pts / 72.0f,
                        app.pts_per_unit, app.measure_metric ? "m" : "ft",
                        app.markups.size(), app.markups.size() == 1 ? "" : "s",
                        app.unsaved_changes ? "  [Unsaved]" : "");
        } else {
            ImGui::TextDisabled("Ready · v%s · %s mode · PDFium (Apache-2.0)",
                                hb::kVersion, app.portable ? "Portable" : "Installed");
        }
        if (hb::ui::fonts().mono) ImGui::PopFont();

        ImGui::End();

        ImGui::Render();
        unsigned char cr = 17, cg = 18, cb = 21;
        hb::ui::get_clear_rgb(app.dark_theme, cr, cg, cb);
        SDL_SetRenderDrawColor(renderer, cr, cg, cb, 255);
        SDL_RenderClear(renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);

        ++frame_counter;
        if (!screenshot_path.empty() && frame_counter >= 5) {
            hb::ui::save_renderer_png(renderer, screenshot_path);
            running = false;
        }
        if (screenshot_path.empty()) SDL_RenderPresent(renderer);
    }

    if (screenshot_path.empty()) {
        int ww = 1360, wh = 820;
        SDL_GetWindowSize(window, &ww, &wh);
        prefs.set_bool("dark_theme", app.dark_theme);
        prefs.set_int("win_w", ww);
        prefs.set_int("win_h", wh);
        prefs.save(prefs_path);
    }

    app.clear_caches();
    app.clear_stamp_textures();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
