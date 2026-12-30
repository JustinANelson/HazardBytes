#include "hb/pdf/document.hpp"
#include "hb/pdf/links.hpp"
#include "hb/pdf/recovery.hpp"
#include "hb/pdf/render_queue.hpp"
#include "hb/pdf/view.hpp"
#include "hb/portable.hpp"
#include "hb/prefs.hpp"
#include "imgui.h"
#include "imgui_internal.h" // SetKeyOwner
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
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctime>
#include <memory>
#include <iterator>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

std::filesystem::path fs_path_from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string utf8(const std::filesystem::path& p) {
    const auto s = p.u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}

struct PendingPathPick {
    std::mutex mutex;
    std::string path;
    bool has_value = false;
    bool cancelled = false;
    SDL_EventType wake_event = SDL_EVENT_USER;
};

void SDLCALL on_path_picked(void* userdata, const char* const* filelist, int /*filter*/) {
    auto* state = static_cast<PendingPathPick*>(userdata);
    if (state == nullptr) return;
    const bool chosen = filelist != nullptr && filelist[0] != nullptr && filelist[0][0] != '\0';
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (chosen) state->path = filelist[0];
        state->has_value = chosen;
        state->cancelled = !chosen;
    }
    SDL_Event ev{};
    ev.type = state->wake_event;
    SDL_PushEvent(&ev);
}

// True when every typed word starts a word (or number) of the name: "piping level 2" finds
// "M3.03 - HVAC PIPING PLAN - LEVEL 2" but not "M3.02 - HVAC PIPING PLAN - LEVEL 1".
bool name_matches(std::string_view name, std::string_view typed) {
    const auto kind = [](char ch) {
        const auto u = static_cast<unsigned char>(ch);
        return std::isdigit(u) ? 1 : (std::isalpha(u) || u >= 0x80) ? 2 : 0;
    };
    const auto lower = [](char ch) { return std::tolower(static_cast<unsigned char>(ch)); };
    std::size_t at = 0;
    while (at < typed.size()) {
        const auto end = std::min(typed.find(' ', at), typed.size());
        const auto word = typed.substr(at, end - at);
        at = end + 1;
        if (word.empty()) continue;
        const bool number = std::all_of(word.begin(), word.end(), [&](char ch) { return kind(ch) == 1; });
        bool found = false;
        for (std::size_t i = 0; !found && i + word.size() <= name.size(); ++i) {
            const std::size_t after = i + word.size();
            if (i > 0 && kind(name[i]) != 0 && kind(name[i]) == kind(name[i - 1])) continue;
            // A plain number has to be the whole number, so "2" is level 2 and not sheet M2.05 or level 20.
            if (number && ((i > 0 && kind(name[i - 1]) != 0) || (after < name.size() && kind(name[after]) == 1))) continue;
            found = std::equal(word.begin(), word.end(), name.begin() + static_cast<std::ptrdiff_t>(i),
                               [&](char a, char b) { return lower(a) == lower(b); });
        }
        if (!found) return false;
    }
    return true;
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
    ZoomArea = 17,
};

// Sharp copy of the visible part of a page.
struct SharpPart {
    SDL_Texture* tex = nullptr;
    int page = -1, rot = -1;
    float zoom = 0.0f;
    int x = 0, y = 0, w = 0, h = 0; // page pixels at `zoom`

    void clear() {
        if (tex != nullptr) SDL_DestroyTexture(tex);
        *this = {};
    }
    // Asks for a drawing of what is in view, unless this is it already.
    void request(hb::pdf::RenderQueue& queue, hb::pdf::RenderSlot slot, const hb::pdf::PdfDocument& doc, int page_index, int rotation,
                 const hb::pdf::ViewState& v, float page_w, float page_h, ImVec2 canvas) const {
        const ImVec2 pad = ImGui::GetStyle().WindowPadding; // the page shows through the padding too
        const int x0 = std::max(0, static_cast<int>(std::floor(-v.pan_x - pad.x)));
        const int y0 = std::max(0, static_cast<int>(std::floor(-v.pan_y - pad.y)));
        const int x1 = static_cast<int>(std::ceil(std::min(page_w * v.zoom, canvas.x + pad.x - v.pan_x)));
        const int y1 = static_cast<int>(std::ceil(std::min(page_h * v.zoom, canvas.y + pad.y - v.pan_y)));
        if (x1 <= x0 || y1 <= y0) return;
        if (page == page_index && rot == rotation && zoom == v.zoom && x == x0 && y == y0 && w == x1 - x0 && h == y1 - y0) return;
        queue.request(slot, {&doc, page_index, rotation, v.zoom, x0, y0, x1 - x0, y1 - y0});
    }
    void receive(SDL_Texture* drawn, const hb::pdf::RenderJob& job) {
        clear();
        tex = drawn;
        page = job.page;
        rot = job.rotation;
        zoom = job.zoom;
        x = job.x;
        y = job.y;
        w = job.w;
        h = job.h;
    }
    // While the view moves, the last sharp part is drawn where it belongs until a new one is ready.
    void draw(ImDrawList* dl, int page_index, int rotation, ImVec2 origin, float now_zoom, ImU32 tint) const {
        if (tex == nullptr || page != page_index || rot != rotation || now_zoom < zoom * 0.5f) return;
        const float k = now_zoom / zoom;
        const ImVec2 d0(origin.x + x * k, origin.y + y * k);
        dl->AddImage(reinterpret_cast<ImTextureID>(tex), d0, ImVec2(d0.x + w * k, d0.y + h * k), ImVec2(0, 0), ImVec2(1, 1), tint);
    }
};

// Whole sheets drawn recently. The best one is shown, stretched if need be, until a better one is ready.
struct PageImages {
    struct Image {
        const hb::pdf::PdfDocument* doc = nullptr;
        int page = -1, rot = 0;
        float zoom = 0.0f;
        SDL_Texture* tex = nullptr; // null if the sheet could not be drawn
        std::size_t bytes = 0;
        int last_used = 0;

        bool is_for(float wanted) const { return std::fabs(zoom - wanted) < wanted * 0.002f; }
    };
    std::vector<Image> images;
    static constexpr std::size_t kBudget = 260u << 20;

    const Image* find(const hb::pdf::PdfDocument* doc, int page, int rot) {
        for (auto& i : images) {
            if (i.doc != doc || i.page != page || i.rot != rot) continue;
            i.last_used = ImGui::GetFrameCount();
            return &i;
        }
        return nullptr;
    }
    // Call before anything is drawn in a frame: it may destroy older images.
    void add(const hb::pdf::RenderJob& job, const hb::pdf::PageBitmap& bmp, SDL_Texture* tex) {
        std::erase_if(images, [&](const Image& i) {
            if (i.doc != job.doc || i.page != job.page || i.rot != job.rotation) return false;
            if (i.tex != nullptr) SDL_DestroyTexture(i.tex);
            return true;
        });
        images.push_back({job.doc, job.page, job.rotation, job.zoom, tex, bmp.bgra.size(), ImGui::GetFrameCount()});
        auto total = [&] {
            std::size_t sum = 0;
            for (const auto& i : images) sum += i.bytes;
            return sum;
        };
        while (images.size() > 2 && total() > kBudget) {
            const auto oldest = std::min_element(images.begin(), images.end(), [](const auto& a, const auto& b) { return a.last_used < b.last_used; });
            if (oldest->last_used >= ImGui::GetFrameCount() - 2) break;
            if (oldest->tex != nullptr) SDL_DestroyTexture(oldest->tex);
            images.erase(oldest);
        }
    }
    void clear() {
        for (auto& i : images) if (i.tex != nullptr) SDL_DestroyTexture(i.tex);
        images.clear();
    }
};

// Puts an image on the system clipboard, for pasting into e-mail, chat or documents.
bool copy_image_to_clipboard(const hb::pdf::PageBitmap& bmp) {
    if (bmp.empty()) return false;
    static std::vector<std::uint8_t> file; // SDL may read it for as long as it stays on the clipboard
    const std::size_t row = (static_cast<std::size_t>(bmp.width) * 3 + 3) / 4 * 4, pixels = row * static_cast<std::size_t>(bmp.height);
    std::vector<std::uint8_t> out(54 + pixels, 0);
    auto put = [&](std::size_t at, std::uint32_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) out[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(v >> (8 * i));
    };
    out[0] = 'B';
    out[1] = 'M';
    put(2, static_cast<std::uint32_t>(out.size()), 4);
    put(10, 54, 4);
    put(14, 40, 4);
    put(18, static_cast<std::uint32_t>(bmp.width), 4);
    put(22, static_cast<std::uint32_t>(bmp.height), 4);
    put(26, 1, 2);
    put(28, 24, 2);
    put(34, static_cast<std::uint32_t>(pixels), 4);
    for (int y = 0; y < bmp.height; ++y) {
        const std::uint8_t* from = &bmp.bgra[static_cast<std::size_t>(bmp.height - 1 - y) * static_cast<std::size_t>(bmp.width) * 4];
        std::uint8_t* to = &out[54 + static_cast<std::size_t>(y) * row];
        for (int x = 0; x < bmp.width; ++x, from += 4, to += 3) {
            to[0] = from[0];
            to[1] = from[1];
            to[2] = from[2];
        }
    }
    SDL_ClearClipboardData();
    file = std::move(out);
    const char* types[] = {"image/bmp"};
    return SDL_SetClipboardData([](void*, const char*, std::size_t* size) -> const void* {
        *size = file.size();
        return file.data();
    }, nullptr, nullptr, types, 1);
}

// Lays out groups of buttons with a line between them. A group that no longer fits moves to the next line as a whole.
class ToolbarRow {
public:
    explicit ToolbarRow(bool& needs_redraw) : needs_redraw_(needs_redraw) {}

    static constexpr float kGap = 17.0f; // between two groups, including the line
    static float width_of(const char* id) { return ImGui::GetStateStorage()->GetFloat(ImGui::GetID(id), 0.0f); }

    void begin(const char* id) {
        const float width = width_of(id); // as measured in the previous frame
        const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
        if (any_ && end_.x + kGap + width <= right) {
            const float x = std::floor(end_.x + kGap * 0.5f);
            ImGui::GetWindowDrawList()->AddLine(ImVec2(x, top_ + 2.0f), ImVec2(x, end_.y - 2.0f),
                                                ImGui::GetColorU32(ImGuiCol_TextDisabled, 0.6f), 1.0f);
            ImGui::SameLine(0.0f, kGap);
        }
        any_ = true;
        id_ = ImGui::GetID(id);
        ImGui::BeginGroup();
    }
    void end() {
        ImGui::EndGroup();
        top_ = ImGui::GetItemRectMin().y;
        end_ = ImGui::GetItemRectMax();
        const float width = ImGui::GetItemRectSize().x;
        float& known = *ImGui::GetStateStorage()->GetFloatRef(id_, 0.0f);
        if (std::fabs(known - width) > 0.5f) {
            known = width;
            needs_redraw_ = true;
        }
    }

private:
    bool& needs_redraw_;
    bool any_ = false;
    ImGuiID id_ = 0;
    float top_ = 0.0f;
    ImVec2 end_{};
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
    bool request_fit_width = false;
    bool request_fit_page = false;
    float request_zoom = 0.0f; // > 0: zoom to this about the middle of the canvas
    // A fit stays on, following page and window size, until the user zooms.
    hb::pdf::FitMode fit_mode = hb::pdf::FitMode::Page;
    int fit_for_page = -1;
    float fit_w = 0.0f, fit_h = 0.0f, fit_canvas_w = 0.0f, fit_canvas_h = 0.0f;

    // Expensive redraws wait until the view has stopped moving.
    hb::pdf::ViewState last_view;
    double last_view_change = 0.0;
    bool view_settling = false;

    // Sharp copy of the visible part of the page, for zooms the whole-page image cannot reach.
    SharpPart sharp, pinned_sharp;
    hb::pdf::ViewState pinned_last_view;
    double pinned_view_change = 0.0;
    bool pinned_settling = false;
    bool split_auto_pin = false; // Side by Side pinned the sheet itself, so closing it unpins

    // Scrolling past the edge of a page turns to the next one.
    bool wheel_scrolls = true;     // false: the wheel zooms
    float request_scroll = 0.0f;   // wheel notches, positive = down
    float edge_scroll = 0.0f;      // notches spent at the edge; one whole notch turns the page
    double last_page_turn = 0.0;
    int pending_page_step = 0;
    int land_step = 0;

    hb::pdf::ViewState view() const { return {zoom, pan_x, pan_y}; }
    void set_view(const hb::pdf::ViewState& v) {
        zoom = v.zoom;
        pan_x = v.pan_x;
        pan_y = v.pan_y;
    }
    void choose_zoom(float z) {
        request_zoom = hb::pdf::clamp_zoom(z);
        fit_mode = hb::pdf::FitMode::None;
    }

    // Pin / Freeze / Split / Visual Diff state
    int pinned_page = -1;
    bool split_view = false;
    bool sync_split_pan = true;
    bool diff_overlay = false;
    float pinned_zoom = 1.0f;
    float pinned_pan_x = 20.0f;
    float pinned_pan_y = 20.0f;

    // Texture caches
    hb::pdf::RenderQueue renders{[] {
        SDL_Event ev{};
        ev.type = SDL_EVENT_USER; // wakes the window to show the result
        SDL_PushEvent(&ev);
    }};
    PageImages images;
    float page_w_pts = 612.0f;
    float page_h_pts = 792.0f;

    float pinned_w_pts = 612.0f;
    float pinned_h_pts = 792.0f;

    SDL_Texture* diff_tex = nullptr;
    hb::pdf::RenderJob diff_job;
    std::vector<hb::pdf::ViewPart> parts_in_view;  // as last drawn, left to right
    std::vector<hb::pdf::ViewPart> parts_to_export;
    bool diff_in_view = false;

    // Shows drawings the background thread has finished. Call before anything is drawn in a frame.
    void collect_renders(SDL_Renderer* renderer) {
        using Slot = hb::pdf::RenderSlot;
        for (auto* old : retired_textures) SDL_DestroyTexture(old);
        retired_textures.clear();
        for (const auto& d : renders.take()) {
            SDL_Texture* tex = create_texture_from_bitmap(renderer, d.bitmap);
            switch (d.slot) {
                case Slot::Sharp: sharp.receive(tex, d.job); break;
                case Slot::LeftSharp: pinned_sharp.receive(tex, d.job); break;
                case Slot::Diff:
                    if (diff_tex != nullptr) SDL_DestroyTexture(diff_tex);
                    diff_tex = tex;
                    diff_job = d.job;
                    break;
                case Slot::Thumb:
                    if (auto& old = thumb_textures[d.job.page]; old != nullptr) SDL_DestroyTexture(old);
                    thumb_textures[d.job.page] = tex;
                    break;
                default: images.add(d.job, d.bitmap, tex); break;
            }
        }
    }

    // Draws a sheet as well as currently possible and asks for something better if needed.
    void draw_sheet(ImDrawList* dl, const hb::pdf::PdfDocument& from, int page, float w_pts, float h_pts, ImVec2 origin,
                    const hb::pdf::ViewState& v, ImVec2 canvas, bool settled, bool left) {
        using Slot = hb::pdf::RenderSlot;
        // The whole-sheet image has a size limit. Past it, or until it is ready, the visible part is drawn by itself.
        const float page_zoom = std::min(v.zoom, hb::pdf::PdfDocument::kMaxPagePixels / std::max(1.0f, std::max(w_pts, h_pts)));
        const auto* image = images.find(&from, page, rotation);
        const bool exact = image != nullptr && image->is_for(page_zoom);
        const bool enlarged = v.zoom > page_zoom * 1.02f;
        const bool all_visible = w_pts * v.zoom <= canvas.x + 1.0f && h_pts * v.zoom <= canvas.y + 1.0f;
        auto& part = left ? pinned_sharp : sharp;
        if (settled && (enlarged || (!exact && !all_visible))) {
            part.request(renders, left ? Slot::LeftSharp : Slot::Sharp, from, page, rotation, v, w_pts, h_pts, canvas);
        }
        if (!exact && (settled || image == nullptr)) {
            renders.request(left ? Slot::LeftPage : Slot::Page, {&from, page, rotation, page_zoom});
        }
        const ImVec2 end(origin.x + w_pts * v.zoom, origin.y + h_pts * v.zoom);
        dl->AddRectFilled(origin, end, IM_COL32_WHITE);
        SDL_Texture* tex = image != nullptr ? image->tex : nullptr;
        if (image == nullptr) {
            const auto thumb = thumb_textures.find(page);
            if (&from == &doc && rotation == 0 && thumb != thumb_textures.end()) tex = thumb->second;
        }
        if (tex != nullptr) {
            dl->AddImage(reinterpret_cast<ImTextureID>(tex), origin, end);
        } else if (image == nullptr) {
            const char* note = "Drawing the sheet...";
            const ImVec2 size = ImGui::CalcTextSize(note), c0 = dl->GetClipRectMin(), c1 = dl->GetClipRectMax();
            dl->AddText(ImVec2((c0.x + c1.x - size.x) * 0.5f, (c0.y + c1.y - size.y) * 0.5f), IM_COL32(120, 120, 120, 255), note);
        }
        if (enlarged || !exact) part.draw(dl, page, rotation, origin, v.zoom, IM_COL32_WHITE);
    }

    // Notes which part of a sheet is on screen, for exporting and copying the view.
    void note_view(const hb::pdf::PdfDocument& from, int page, float page_w, float page_h, ImVec2 origin, float z, ImVec2 canvas_at, ImVec2 canvas) {
        const auto [x0, y0] = screen_to_pdf(canvas_at, page_w, page_h, origin, z, rotation);
        const auto [x1, y1] = screen_to_pdf(ImVec2(canvas_at.x + canvas.x, canvas_at.y + canvas.y), page_w, page_h, origin, z, rotation);
        const hb::pdf::PdfRect seen{std::max(0.0f, std::min(x0, x1)), std::max(0.0f, std::min(y0, y1)),
                                    std::min(page_w, std::max(x0, x1)), std::min(page_h, std::max(y0, y1))};
        if (seen.right - seen.left < 1.0f || seen.top - seen.bottom < 1.0f) return;
        parts_in_view.push_back({&from, &from == &doc && !diff_in_view ? &markups : nullptr, page, seen, rotation});
    }

    std::string view_file_name() const {
        std::string name = utf8(doc.path().stem());
        for (const auto& part : parts_in_view) {
            const auto number = part.doc == &doc && part.page_index < static_cast<int>(sheet_names.size())
                                    ? hb::pdf::sheet_number_in(sheet_names[static_cast<std::size_t>(part.page_index)]) : std::string{};
            name += "_" + (number.empty() ? "p" + std::to_string(part.page_index + 1) : number);
        }
        return name + "_view.pdf";
    }

    void export_view(SDL_Window* window) {
        if (parts_in_view.empty() || diff_in_view) return;
        parts_to_export = parts_in_view;
        static constexpr SDL_DialogFileFilter kPdf[] = {{"PDF files", "pdf"}, {"All files", "*"}};
        hb::ui::show_save_dialog(on_path_picked, &export_view_pick, window, kPdf, 2, view_file_name().c_str());
    }

    void copy_view() {
        if (parts_in_view.empty()) return;
        // Twice the size on screen, so small lettering stays readable when pasted.
        const float scale = std::max(1.0f, zoom * 2.0f);
        hb::pdf::PageBitmap image;
        if (diff_in_view && parts_in_view.size() == 2) {
            image = hb::pdf::compute_visual_diff(hb::pdf::render_view({parts_in_view[0]}, scale), hb::pdf::render_view({parts_in_view[1]}, scale));
        } else {
            image = hb::pdf::render_view(parts_in_view, scale);
        }
        const bool ok = copy_image_to_clipboard(image);
        show_toast(ok ? "View copied. Paste it into an e-mail, chat or document." : "The view could not be copied.");
    }

    std::unordered_map<std::uint32_t, SDL_Texture*> stamp_textures;
    std::unordered_map<std::uint32_t, std::pair<int, int>> stamp_sizes; // in pixels, as made for the screen
    std::vector<SDL_Texture*> retired_textures;                         // may still be used by the frame being built

    // Tools & markups
    ToolMode tool = ToolMode::Pan;
    ToolMode tool_before_zoom = ToolMode::Pan;
    bool dragging_zoom = false;
    bool dragging_left_zoom = false; // the same on the left sheet, side by side
    ImVec2 zoom_drag_start{}; // canvas pixels
    void toggle_zoom_area() {
        dragging_zoom = dragging_left_zoom = false;
        if (tool == ToolMode::ZoomArea) {
            tool = tool_before_zoom;
        } else {
            tool_before_zoom = tool;
            tool = ToolMode::ZoomArea;
        }
    }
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
    bool open_shortcuts = false;
    PendingPathPick save_flat_pick;

    struct ToolPreset {
        std::string name;
        int tool_mode = 0;
        int color_idx = 0;
        float stroke_width = 2.5f;
        float font_size = 13.0f;
    };
    std::vector<ToolPreset> tool_chest = default_tool_chest();

    static std::vector<ToolPreset> default_tool_chest() {
        auto make = [](const char* name, ToolMode mode, int color, float width) {
            return ToolPreset{name, static_cast<int>(mode), color, width, 13.0f};
        };
        return {
            make("Needs correction", ToolMode::Cloud, 0, 2.5f),
            make("Correction note", ToolMode::Callout, 0, 2.5f),
            make("Question / RFI", ToolMode::Callout, 1, 2.5f),
            make("Look at this", ToolMode::Highlight, 2, 2.5f),
            make("Checked, OK", ToolMode::Highlight, 3, 2.5f),
            make("Field note", ToolMode::Comment, 2, 2.5f),
            make("Redline pen", ToolMode::Freehand, 0, 4.0f),
        };
    }

    // The tools a preset can hold; null for the others, such as Pan.
    static const char* preset_tool_name(int mode) {
        switch (static_cast<ToolMode>(mode)) {
            case ToolMode::AddText: return "Text";
            case ToolMode::Comment: return "Comment";
            case ToolMode::Callout: return "Callout";
            case ToolMode::Highlight: return "Highlight";
            case ToolMode::Cloud: return "Cloud";
            case ToolMode::Box: return "Box";
            case ToolMode::Arrow: return "Arrow";
            case ToolMode::Freehand: return "Pen";
            case ToolMode::Measure: return "Measure";
            case ToolMode::Area: return "Area";
            default: return nullptr;
        }
    }

    // One preset per "|": tool,color,width,font size,name
    std::string tool_chest_text() const {
        std::string out;
        for (const auto& t : tool_chest) {
            char numbers[64];
            std::snprintf(numbers, sizeof(numbers), "%d,%d,%d,%d,", t.tool_mode, t.color_idx,
                          static_cast<int>(std::lround(t.stroke_width * 10.0f)), static_cast<int>(std::lround(t.font_size)));
            std::string name = t.name;
            std::replace(name.begin(), name.end(), '|', '/');
            if (!out.empty()) out += '|';
            out += numbers + name;
        }
        return out.empty() ? "none" : out;
    }
    void load_tool_chest(const std::string& text) {
        if (text.empty()) return; // never changed: keep the ones supplied
        tool_chest.clear();
        std::size_t from = 0;
        while (from < text.size()) {
            const std::size_t to = std::min(text.find('|', from), text.size());
            const std::string item = text.substr(from, to - from);
            from = to + 1;
            int mode = 0, color = 0, width = 0, font = 0, used = 0;
            if (std::sscanf(item.c_str(), "%d,%d,%d,%d,%n", &mode, &color, &width, &font, &used) != 4 || used <= 0) continue;
            if (preset_tool_name(mode) == nullptr || static_cast<std::size_t>(used) >= item.size()) continue;
            tool_chest.push_back({item.substr(static_cast<std::size_t>(used)), mode,
                                  std::clamp(color, 0, static_cast<int>(std::size(kPalette)) - 1),
                                  std::clamp(static_cast<float>(width) / 10.0f, 1.0f, 12.0f),
                                  std::clamp(static_cast<float>(font), 8.0f, 48.0f)});
        }
    }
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
    void add_markup(hb::pdf::MarkupItem m) {
        push_undo();
        markups.push_back(std::move(m));
    }

    // Named takeoff counts. Pins hold the name, so the list follows undo, delete and reopening.
    struct Count {
        std::string name;
        std::uint32_t color = 0;
        int total = 0, on_page = 0, last_number = 0;
    };
    std::vector<Count> counts;
    std::string active_count;
    char count_name_buf[96]{};
    Count* find_count(const std::string& name) {
        for (auto& c : counts) if (c.name == name) return &c;
        return nullptr;
    }
    void sync_counts() {
        for (auto& c : counts) c.total = c.on_page = c.last_number = 0;
        for (auto& m : markups) {
            if (m.kind != hb::pdf::MarkupKind::CountPin) continue;
            if (m.group.empty()) m.group = "Count 1"; // saved before counts had names
            auto* c = find_count(m.group);
            if (c == nullptr) c = &counts.emplace_back(Count{m.group});
            c->color = m.color_rgba;
            ++c->total;
            c->on_page += m.page_index == current_page ? 1 : 0;
            c->last_number = std::max(c->last_number, std::atoi(m.text.c_str()));
        }
        std::erase_if(counts, [&](const Count& c) { return c.total == 0 && c.name != active_count; });
        if (find_count(active_count) == nullptr) active_count = counts.empty() ? std::string() : counts.back().name;
    }
    void start_count(std::uint32_t color) {
        int n = 1;
        while (find_count("Count " + std::to_string(n)) != nullptr) ++n;
        active_count = "Count " + std::to_string(n);
        counts.push_back(Count{active_count, color});
    }
    // Renames in the undo history too, so undoing a pin cannot bring the old name back.
    bool rename_count(const std::string& to) {
        if (to.empty() || to == active_count) return !to.empty();
        if (find_count(to) != nullptr) return false;
        auto apply = [&](std::vector<hb::pdf::MarkupItem>& list) {
            for (auto& m : list) {
                if (m.kind == hb::pdf::MarkupKind::CountPin && (m.group.empty() ? "Count 1" : m.group) == active_count) m.group = to;
            }
        };
        apply(markups);
        for (auto& l : undo_stack) apply(l);
        for (auto& l : redo_stack) apply(l);
        if (auto* c = find_count(active_count)) {
            if (c->total > 0) unsaved_changes = true;
            c->name = to;
        }
        active_count = to;
        return true;
    }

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

    ~PdfAppState() {
        renders.stop();
        stop_reading_text();
    }

    // The text of every sheet is read once in the background, so searches don't have to wait for it.
    // The window only looks at the first text_pages_read entries; the thread only writes later ones.
    std::vector<hb::pdf::PageText> page_text;
    std::vector<std::vector<hb::pdf::SheetLink>> stored_links;
    std::atomic<int> text_pages_read{0};
    std::atomic<int> pages_without_text{0};
    std::atomic<bool> text_stop{false};
    std::thread text_worker;
    void stop_reading_text() {
        text_stop = true;
        if (text_worker.joinable()) text_worker.join();
        text_pages_read = 0;
        page_text.clear();
        stored_links.clear();
    }
    void start_reading_text() {
        stop_reading_text();
        text_stop = false;
        pages_without_text = 0;
        page_text.resize(static_cast<std::size_t>(doc.page_count()));
        stored_links.resize(page_text.size());
        text_worker = std::thread([this] {
            for (int i = 0; i < static_cast<int>(page_text.size()) && !text_stop; ++i) {
                page_text[static_cast<std::size_t>(i)] = doc.read_page_text(i);
                stored_links[static_cast<std::size_t>(i)] = doc.read_links(i);
                if (page_text[static_cast<std::size_t>(i)].text.empty()) ++pages_without_text;
                text_pages_read = i + 1;
                if (i % 20 == 0 || i + 1 == static_cast<int>(page_text.size())) { // new sheet links may have turned up
                    SDL_Event ev{};
                    ev.type = SDL_EVENT_USER;
                    SDL_PushEvent(&ev);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2)); // lets waiting drawing work go first
            }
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
    std::vector<std::pair<float, float>> drag_orig_points;
    ImVec2 drag_corner{};          // resize: the screen corner that stays put
    float drag_orig_font = 0.0f, drag_orig_w = 1.0f;
    bool drag_needs_undo = false;  // saved once the markup really moves
    hb::pdf::MarkupItem active_draft{};

    // Copy / Paste snapshot clipboard
    hb::pdf::SharedBitmap clip_bitmap;
    float clip_w_pts = 0.0f;
    float clip_h_pts = 0.0f;

    // Text / comment popup editor
    bool open_text_editor = false;
    std::uint32_t edit_markup_id = 0;
    char edit_buf[16384]{};
    bool edit_is_new = false;
    void edit_text(const hb::pdf::MarkupItem& m, bool is_new) {
        edit_markup_id = selected_markup_id = m.id;
        std::snprintf(edit_buf, sizeof(edit_buf), "%s", m.text.c_str());
        edit_is_new = is_new;
        open_text_editor = true;
        dragging_pan = dragging_move = dragging_resize = false;
    }
    // Takes back a markup that was added but never given any text, leaving no trace in Undo.
    void discard_new_markup(std::uint32_t id) {
        std::erase_if(markups, [id](const auto& m) { return m.id == id; });
        if (!undo_stack.empty()) undo_stack.pop_back();
        selected_markup_id = 0;
    }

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
    bool focus_search = false;
    std::vector<hb::pdf::SearchMatch> search_matches;
    int active_match_idx = -1;
    static constexpr int kMaxMatches = 5000;
    std::string searched_for;      // what the results belong to
    int search_next_page = 0;      // sheets before this one have been searched
    bool searching = false;        // still waiting for sheets to be read
    bool reveal_match = false;     // bring the active match into view
    bool scroll_to_match = false;  // and its row in the list

    std::vector<std::string> sheet_names; // from the outline; empty where it has none
    char outline_filter_buf[128]{};
    char picker_filter_buf[128]{};
    bool open_right_picker = false;
    int thumbs_last_frame = -10;

    std::string sheet_label(int page) const {
        std::string label = "P." + std::to_string(page + 1);
        if (page >= 0 && page < static_cast<int>(sheet_names.size()) && !sheet_names[static_cast<std::size_t>(page)].empty()) {
            label += "  " + sheet_names[static_cast<std::size_t>(page)];
        }
        return label;
    }

    // Sheet numbers come from the outline, then the page labels, then the title blocks as they are read.
    hb::pdf::SheetIndex sheet_index;
    std::vector<bool> sheet_has_number;
    int title_blocks_checked = 0;
    std::unordered_map<int, std::vector<hb::pdf::SheetLink>> page_links;
    bool show_links = true;
    int link_menu_page = -1;
    bool link_pressed = false;
    hb::pdf::SheetLink pressed_link;

    void name_sheets() {
        const auto total = static_cast<std::size_t>(std::max(0, doc.page_count()));
        sheet_names.assign(total, {});
        std::vector<int> depth(total, -1);
        for (const auto& b : outline_bookmarks) { // a sheet's own entry is deeper than its section's
            if (b.page_index < 0 || b.page_index >= static_cast<int>(total)) continue;
            const auto i = static_cast<std::size_t>(b.page_index);
            if (b.depth > depth[i]) {
                depth[i] = b.depth;
                sheet_names[i] = b.title;
            }
        }
        sheet_index.clear();
        page_links.clear();
        sheet_has_number.assign(total, false);
        title_blocks_checked = 0;
        for (std::size_t i = 0; i < total; ++i) {
            auto number = hb::pdf::sheet_number_in(sheet_names[i]);
            if (number.empty()) {
                const auto label = doc.page_label(static_cast<int>(i));
                number = hb::pdf::sheet_number_in(label);
                if (!number.empty() && sheet_names[i].empty()) sheet_names[i] = label;
            }
            if (number.empty()) continue;
            sheet_index.add(number, static_cast<int>(i));
            sheet_has_number[i] = true;
        }
    }

    void read_title_blocks() {
        bool changed = false;
        for (const int ready = text_pages_read; title_blocks_checked < ready; ++title_blocks_checked) {
            const auto i = static_cast<std::size_t>(title_blocks_checked);
            if (sheet_has_number[i]) continue;
            float w = 0.0f, h = 0.0f;
            doc.page_size_pts(title_blocks_checked, w, h);
            const auto number = hb::pdf::title_block_number(page_text[i], w, h);
            if (number.empty()) continue;
            sheet_index.add(number, title_blocks_checked);
            sheet_has_number[i] = true;
            changed = true;
            if (sheet_names[i].empty()) sheet_names[i] = number;
        }
        if (changed) page_links.clear();
    }

    const std::vector<hb::pdf::SheetLink>& links_on(int page) {
        static const std::vector<hb::pdf::SheetLink> kNone;
        if (page >= text_pages_read) return kNone; // still being read
        const auto [it, is_new] = page_links.try_emplace(page);
        auto& links = it->second;
        if (is_new) {
            const auto& stored = stored_links[static_cast<std::size_t>(page)];
            links = stored;
            for (auto& found : hb::pdf::find_sheet_links(page_text[static_cast<std::size_t>(page)], page, sheet_index)) {
                const float cx = (found.box.left + found.box.right) * 0.5f, cy = (found.box.bottom + found.box.top) * 0.5f;
                const bool known = std::any_of(stored.begin(), stored.end(), [&](const auto& l) { return l.box.contains(cx, cy); });
                if (!known) links.push_back(std::move(found)); // the drawing's own links win
            }
        }
        return links;
    }

    // Marks the links on a page and returns the one under the mouse, if any.
    const hb::pdf::SheetLink* draw_links(ImDrawList* dl, int page, float w_pts, float h_pts, ImVec2 origin, float z, bool can_hover) {
        if (!show_links) return nullptr;
        const hb::pdf::SheetLink* hovered = nullptr;
        float nearest = 0.0f;
        ImVec2 hover_mn, hover_mx;
        const ImVec2 c0 = dl->GetClipRectMin(), c1 = dl->GetClipRectMax(), mouse = ImGui::GetIO().MousePos;
        for (const auto& l : links_on(page)) {
            const ImVec2 a = pdf_to_screen(l.box.left, l.box.top, w_pts, h_pts, origin, z, rotation);
            const ImVec2 b = pdf_to_screen(l.box.right, l.box.bottom, w_pts, h_pts, origin, z, rotation);
            const ImVec2 mn(std::min(a.x, b.x) - 2.0f, std::min(a.y, b.y) - 1.0f), mx(std::max(a.x, b.x) + 2.0f, std::max(a.y, b.y) + 1.0f);
            if (mx.x < c0.x || mx.y < c0.y || mn.x > c1.x || mn.y > c1.y) continue;
            dl->AddRectFilled(mn, mx, IM_COL32(37, 99, 235, 34), 2.0f);
            if (mx.y - mn.y > 9.0f) dl->AddLine(ImVec2(mn.x, mx.y), mx, IM_COL32(37, 99, 235, 190), 1.0f);
            // Tiny lettering still gets a comfortable target; the closest link wins where they crowd.
            const float grow_x = std::max(0.0f, 7.0f - (mx.x - mn.x) * 0.5f), grow_y = std::max(0.0f, 7.0f - (mx.y - mn.y) * 0.5f);
            if (!can_hover || mouse.x < mn.x - grow_x || mouse.x > mx.x + grow_x || mouse.y < mn.y - grow_y || mouse.y > mx.y + grow_y) continue;
            const float dx = std::max({mn.x - mouse.x, mouse.x - mx.x, 0.0f}), dy = std::max({mn.y - mouse.y, mouse.y - mx.y, 0.0f});
            if (hovered != nullptr && dx * dx + dy * dy >= nearest) continue;
            nearest = dx * dx + dy * dy;
            hovered = &l;
            hover_mn = mn;
            hover_mx = mx;
        }
        if (hovered != nullptr) {
            dl->AddRectFilled(hover_mn, hover_mx, IM_COL32(37, 99, 235, 80), 2.0f);
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            ImGui::SetTooltip("%s%s%s\nClick to open, right-click for side by side", sheet_label(hovered->target_page).c_str(),
                              hovered->detail.empty() ? "" : "\nDetail ", hovered->detail.c_str());
        }
        return hovered;
    }

    // Where you were before a jump, for Back and Forward.
    struct Place {
        int page = 0;
        hb::pdf::ViewState view;
        hb::pdf::FitMode fit = hb::pdf::FitMode::Page;
    };
    std::vector<Place> places_back, places_forward;
    bool restore_view = false;
    hb::pdf::ViewState view_to_restore;
    bool reveal_spot = false;         // bring this point of the current page into view
    float spot_x = 0.0f, spot_y = 0.0f, spot_size = 0.0f; // size 0: leave the zoom alone
    int spot_page = -1;
    double spot_until = 0.0;

    Place this_place() const { return {current_page, {zoom, pan_x, pan_y}, fit_mode}; }
    void remember_place() {
        places_back.push_back(this_place());
        if (places_back.size() > 100) places_back.erase(places_back.begin());
        places_forward.clear();
    }
    void step_history(std::vector<Place>& from, std::vector<Place>& to) {
        if (from.empty() || !doc.is_open()) return;
        to.push_back(this_place());
        const Place p = from.back();
        from.pop_back();
        go_to_page(p.page, false);
        fit_mode = p.fit;
        reveal_spot = false;
        if (p.fit == hb::pdf::FitMode::Page) {
            request_fit_page = true;
        } else {
            restore_view = true;
            view_to_restore = p.view;
        }
    }

    void follow_link(const hb::pdf::SheetLink l) {
        remember_place();
        go_to_page(l.target_page, false);
        hb::pdf::PdfRect title;
        if (!l.detail.empty() && l.target_page < text_pages_read &&
            hb::pdf::find_detail_title(page_text[static_cast<std::size_t>(l.target_page)], l.detail, title)) {
            spot_x = (title.left + title.right) * 0.5f;
            spot_y = (title.bottom + title.top) * 0.5f;
            spot_size = std::max(1.0f, std::max(title.width(), title.height()));
            spot_page = l.target_page;
            spot_until = ImGui::GetTime() + 4.0;
            reveal_spot = true;
        } else if (l.has_spot && fit_mode == hb::pdf::FitMode::None) {
            spot_x = l.spot_x;
            spot_y = l.spot_y;
            spot_size = 0.0f;
            reveal_spot = true;
        } else {
            request_fit_page = true;
        }
        show_toast(sheet_label(l.target_page) + "  -  Back or Alt+Left returns", 4.5);
    }

    // Two sheets of this file next to each other.
    void open_beside(int left, int right) {
        if (compare_doc.is_open()) {
            compare_doc.close();
            clear_caches();
        }
        if (pinned_page < 0) split_auto_pin = true;
        pinned_page = left;
        diff_overlay = false;
        if (!split_view) request_fit_page = true;
        split_view = true;
        go_to_page(right);
    }

    // Right-click menu for the item just drawn, wherever sheets are listed.
    void sheet_menu(int page) {
        if (!ImGui::BeginPopupContextItem("##sheet_menu")) return;
        sheet_menu_items(page);
        ImGui::EndPopup();
    }

    void link_menu(const hb::pdf::SheetLink* hovered) {
        if (hovered != nullptr && ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
            link_menu_page = hovered->target_page;
            ImGui::OpenPopup("##link_menu");
        }
        if (!ImGui::BeginPopup("##link_menu")) return;
        sheet_menu_items(link_menu_page);
        ImGui::EndPopup();
    }

    void sheet_menu_items(int page) {
        ImGui::TextDisabled("%s", sheet_label(page).c_str());
        ImGui::Separator();
        if (split_view && pinned_page >= 0 && !compare_doc.is_open()) {
            if (ImGui::MenuItem("Show on the left")) pinned_page = page;
            if (ImGui::MenuItem("Show on the right")) go_to_page(page);
        } else {
            const std::string beside = "Side by side with " + sheet_label(current_page);
            if (ImGui::MenuItem(beside.c_str(), nullptr, false, page != current_page)) open_beside(current_page, page);
            if (ImGui::MenuItem("Go to this sheet")) go_to_page(page);
        }
    }

    // A drop-down of all sheets that narrows down as you type.
    bool sheet_picker(const char* id, int& page, float width, bool open_now) {
        if (open_now) ImGui::OpenPopupEx(ImHashStr("##ComboPopup", 0, ImGui::GetID(id)), ImGuiPopupFlags_None);
        ImGui::SetNextItemWidth(width);
        const std::string label = sheet_label(page);
        bool picked = false;
        if (ImGui::BeginCombo(id, label.c_str(), ImGuiComboFlags_HeightLargest)) {
            const bool appearing = ImGui::IsWindowAppearing();
            if (appearing) {
                picker_filter_buf[0] = '\0';
                ImGui::SetKeyboardFocusHere();
            }
            ImGui::SetNextItemWidth(460.0f);
            const bool enter = ImGui::InputTextWithHint("##pick_filter", "Type part of a name or a page number...", picker_filter_buf,
                                                        sizeof(picker_filter_buf), ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::BeginChild("##pick_list", ImVec2(460.0f, 340.0f));
            bool any = false;
            for (int i = 0; i < doc.page_count(); ++i) {
                const std::string name = sheet_label(i);
                if (std::to_string(i + 1) != picker_filter_buf &&
                    !name_matches(std::string_view(name).substr(name.find(' ') == std::string::npos ? 0 : name.find(' ')), picker_filter_buf)) continue;
                ImGui::PushID(i);
                const bool chosen = ImGui::Selectable(name.c_str(), i == page) || (enter && !any);
                if (appearing && i == page) ImGui::SetScrollHereY();
                ImGui::PopID();
                any = true;
                if (chosen) {
                    page = i;
                    picked = true;
                    break;
                }
            }
            if (!any) ImGui::TextDisabled("No sheet has that name.");
            ImGui::EndChild();
            if (picked) ImGui::CloseCurrentPopup();
            ImGui::EndCombo();
        } else if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s\nClick to choose another sheet", label.c_str());
        }
        return picked;
    }

    // Area polygon takeoff draft & on-disk reload watch
    std::vector<std::pair<float, float>> area_draft_pts;
    double next_mtime_check_sec = 0.0;
    bool disk_changed_banner = false;

    PendingPathPick open_pick;
    PendingPathPick save_pick;
    PendingPathPick compare_pick;
    PendingPathPick export_png_pick;
    PendingPathPick export_csv_pick;
    PendingPathPick export_view_pick;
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
        renders.reset();
        images.clear();
        parts_in_view.clear();
        parts_to_export.clear();
        if (diff_tex != nullptr) { SDL_DestroyTexture(diff_tex); diff_tex = nullptr; }
        sharp.clear();
        pinned_sharp.clear();
        diff_job = {};
        clear_thumb_textures();
    }

    void clear_stamp_textures() {
        for (auto& [id, tex] : stamp_textures) {
            if (tex != nullptr) SDL_DestroyTexture(tex);
        }
        stamp_textures.clear();
        stamp_sizes.clear();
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

    // --- Files used before, and where you were in them ---
    struct Recent {
        std::string path;
        int page = 0, rotation = 0;
        hb::pdf::FitMode fit = hb::pdf::FitMode::Page;
        hb::pdf::ViewState view;
    };
    static constexpr int kMaxRecent = 12;
    std::vector<Recent> recents;
    hb::Prefs* prefs = nullptr; // null for screenshots, which leave no traces
    std::filesystem::path prefs_path;

    // Other windows of the app write the same file, so it is read again before each change.
    template <class Change> void change_prefs(Change change) {
        if (prefs == nullptr) return;
        prefs->load(prefs_path);
        change(*prefs);
        prefs->save(prefs_path);
    }
    static std::string recent_key(int i) { return "recent_" + std::string(i < 10 ? "0" : "") + std::to_string(i); }
    void load_recents() {
        recents.clear();
        if (prefs == nullptr) return;
        for (int i = 0; i < kMaxRecent; ++i) {
            const std::string text = prefs->get_string(recent_key(i));
            Recent f;
            int fit = 0, used = 0;
            if (std::sscanf(text.c_str(), "%d,%d,%d,%f,%f,%f|%n", &f.page, &f.rotation, &fit, &f.view.zoom,
                            &f.view.pan_x, &f.view.pan_y, &used) != 6 || used <= 0) continue;
            f.path = text.substr(static_cast<std::size_t>(used));
            if (f.path.empty() || !std::isfinite(f.view.zoom) || !std::isfinite(f.view.pan_x) || !std::isfinite(f.view.pan_y)) continue;
            f.fit = static_cast<hb::pdf::FitMode>(std::clamp(fit, 0, 2));
            f.rotation &= 3;
            f.view.zoom = hb::pdf::clamp_zoom(f.view.zoom);
            recents.push_back(std::move(f));
        }
    }
    void store_recents() {
        for (int i = 0; i < kMaxRecent; ++i) {
            std::string text;
            if (i < static_cast<int>(recents.size())) {
                const auto& f = recents[static_cast<std::size_t>(i)];
                char numbers[128];
                std::snprintf(numbers, sizeof(numbers), "%d,%d,%d,%.6f,%.1f,%.1f|", f.page, f.rotation,
                              static_cast<int>(f.fit), f.view.zoom, f.view.pan_x, f.view.pan_y);
                text = numbers + f.path;
            }
            prefs->set_string(recent_key(i), text);
        }
    }
    static std::string full_name(const std::filesystem::path& p) {
        std::error_code ec;
        const auto full = std::filesystem::absolute(p, ec);
        return utf8((ec ? p : full).lexically_normal());
    }
    void remember_file() {
        if (!doc.is_open()) return;
        change_prefs([&](hb::Prefs&) {
            load_recents();
            const Recent here{full_name(doc.path()), current_page, rotation, fit_mode, view()};
            std::erase_if(recents, [&](const Recent& f) { return f.path == here.path; });
            recents.insert(recents.begin(), here);
            if (recents.size() > static_cast<std::size_t>(kMaxRecent)) recents.resize(static_cast<std::size_t>(kMaxRecent));
            store_recents();
        });
    }
    void forget_files(const std::string& only = {}) {
        change_prefs([&](hb::Prefs&) {
            load_recents();
            if (only.empty()) recents.clear();
            else std::erase_if(recents, [&](const Recent& f) { return f.path == only; });
            store_recents();
        });
    }

    // --- Recovery copy of unsaved markups ---
    std::unique_ptr<hb::pdf::RecoveryFile> recovery; // null for screenshots
    std::vector<hb::pdf::MarkupItem> recovery_has;   // what the recovery copy holds
    bool recovery_check = false;                     // something happened since the last look
    bool recovery_warned = false;
    std::uint64_t next_recovery = 0;
    std::vector<std::string> saved_uids; // markups in the file as opened or saved since
    struct Leftover {
        std::filesystem::path file;
        hb::pdf::UnsavedWork work;
    };
    std::vector<Leftover> leftovers; // from a run that did not end normally
    bool open_leftovers = false;
    int restore_next = -1, discard_asked = -1;

    void drop_recovery() {
        if (recovery) recovery->remove();
        recovery_has.clear();
        next_recovery = 0;
    }
    void keep_recovery() {
        if (!recovery || !recovery_check || !unsaved_changes || !doc.is_open()) {
            recovery_check = false;
            return;
        }
        if (SDL_GetTicks() < next_recovery) return;
        next_recovery = SDL_GetTicks() + 5000;
        name_markups();
        if (hb::pdf::same_markups(markups, recovery_has)) {
            recovery_check = false;
            return;
        }
        if (!recovery->write({full_path(doc.path()), 0, current_page, saved_uids, markups})) return; // still busy
        recovery_has = markups;
        recovery_check = false;
        if (!recovery->last_write_worked() && !recovery_warned) {
            recovery_warned = true;
            show_toast("Could not write the recovery copy of your markups. Save often.", 10.0);
        }
    }
    static std::filesystem::path full_path(const std::filesystem::path& p) { return fs_path_from_utf8(full_name(p)); }
    void find_leftovers() {
        if (!recovery) return;
        for (const auto& file : recovery->leftovers()) {
            Leftover l{file, {}};
            if (hb::pdf::read_unsaved_work(file, l.work)) leftovers.push_back(std::move(l));
        }
        open_leftovers = !leftovers.empty();
    }
    void restore_leftover(int index) {
        if (index < 0 || index >= static_cast<int>(leftovers.size())) return;
        const Leftover l = std::move(leftovers[static_cast<std::size_t>(index)]);
        leftovers.clear();
        if (!open_file(l.work.source)) {
            show_toast("Cannot open " + utf8(l.work.source) + ". Your markups are kept and offered again next time.", 12.0);
            return;
        }
        markups = hb::pdf::merge_markups(l.work.markups, l.work.known_uids, markups);
        for (auto& m : markups) m.id = next_markup_id++;
        unsaved_changes = true;
        go_to_page(l.work.page_index, false);
        // The old copy goes only once the new one is safely written.
        if (recovery->write({full_path(doc.path()), 0, current_page, saved_uids, markups}) && recovery->finish()) {
            recovery_has = markups;
            std::error_code ec;
            std::filesystem::remove(l.file, ec);
        }
        show_toast("Restored " + std::to_string(markups.size()) + " markups. Save to keep them.", 8.0);
    }

    // --- Saving, and leaving a document that has unsaved markups ---
    enum class Next { Nothing, Close, OpenFile };
    Next next = Next::Nothing;
    std::filesystem::path next_file, open_next;
    bool ask_unsaved = false, quit = false;
    bool save_in_place = false; // the file already holds our markups, so Save writes into it
    double text_first_until = 0.0;
    bool editing_text = false;

    static constexpr SDL_DialogFileFilter kPdfFiles[] = {{"PDF files", "pdf"}, {"All files", "*"}};
    void choose_file(SDL_Window* window) {
        SDL_ShowOpenFileDialog(on_path_picked, &open_pick, window, kPdfFiles, 2, nullptr, false);
    }
    void leave_document(Next what, std::filesystem::path file = {}) {
        if (editing_text) { // the text being typed would be lost
            text_first_until = ImGui::GetTime() + 5.0;
            return;
        }
        next = what;
        next_file = std::move(file);
        if (unsaved_changes && doc.is_open()) ask_unsaved = true;
        else go_on();
    }
    // Does what was waiting for the save or for the answer to the question.
    void go_on() {
        if (next == Next::Close) {
            remember_file();
            drop_recovery();
            quit = true;
        } else if (next == Next::OpenFile) {
            open_next = std::move(next_file);
        }
        next = Next::Nothing;
    }
    bool save_to(const std::filesystem::path& to) {
        std::string err;
        name_markups();
        if (!doc.save_copy(to, markups, &err, false)) {
            show_toast("Save failed: " + err + (save_in_place ? "  Save as... (Ctrl+Shift+S) writes a new file." : ""), 10.0);
            return false;
        }
        const bool moved = full_name(to) != full_name(doc.path());
        const bool first = moved && !save_in_place;
        if (moved) remember_file(); // the place in the file we are leaving
        doc.continue_in(to);
        for (const auto& m : markups) saved_uids.push_back(m.uid);
        if (moved && !custom_bookmarks.empty()) hb::pdf::save_custom_bookmarks(to, custom_bookmarks);
        save_in_place = true;
        unsaved_changes = disk_changed_banner = false;
        drop_recovery();
        remember_file();
        const std::string name = utf8(to.filename());
        show_toast(!moved ? "Saved " + name
                          : "Saved. You are now working in " + name + (first ? "; the original is unchanged." : "."), 6.0);
        return true;
    }
    void save(SDL_Window* window, bool choose_name) {
        if (!doc.is_open()) return;
        if (save_in_place && !choose_name) {
            if (doc.has_changed_on_disk()) { // saving would undo somebody else's work
                disk_changed_banner = true;
                next = Next::Nothing;
                show_toast("Not saved: another program changed this file. Click Reload (it keeps your markups), then save.", 12.0);
            } else if (save_to(doc.path())) {
                go_on();
            } else {
                next = Next::Nothing;
            }
            return;
        }
        auto name = full_path(doc.path());
        if (!save_in_place && !utf8(name.stem()).ends_with("_marked")) {
            name.replace_filename(fs_path_from_utf8(utf8(name.stem()) + "_marked.pdf"));
        }
        hb::ui::show_save_dialog(on_path_picked, &save_pick, window, kPdfFiles, 2, utf8(name.make_preferred()).c_str());
    }
    void save_as_picked(const std::string& picked) {
        auto to = fs_path_from_utf8(picked);
        std::string ext = utf8(to.extension());
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::error_code ec;
        if (ext != ".pdf") {
            to += ".pdf";
            if (std::filesystem::exists(to, ec)) { // the save window only asked about the name without .pdf
                next = Next::Nothing;
                show_toast("Not saved: " + utf8(to.filename()) + " already exists. Pick it in the list to replace it.", 10.0);
                return;
            }
        }
        if (save_to(to)) go_on();
        else next = Next::Nothing;
    }

    bool open_file(const std::filesystem::path& file) {
        const std::filesystem::path p = full_path(file);
        std::string err;
        remember_file();
        stop_reading_text();
        if (!doc.open(p, &err)) {
            if (doc.is_open()) start_reading_text(); // the current one stays open
            show_toast("Cannot open " + utf8(p.filename()) + ": " + err, 8.0);
            return false;
        }
        drop_recovery();
        clear_caches();
        clear_stamp_textures();
        undo_stack.clear();
        redo_stack.clear();
        markups = doc.saved_markups();
        saved_uids.clear();
        for (auto& m : markups) {
            m.id = next_markup_id++;
            saved_uids.push_back(m.uid);
        }
        save_in_place = !markups.empty();
        counts.clear();
        active_count.clear();
        split_auto_pin = false;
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
        name_sheets();
        places_back.clear();
        places_forward.clear();
        reveal_spot = restore_view = link_pressed = false;
        spot_page = -1;
        clear_search();
        start_reading_text();
        for (const auto& f : recents) { // back to where you were
            if (f.path != utf8(p)) continue;
            current_page = std::clamp(f.page, 0, std::max(0, doc.page_count() - 1));
            page_jump_input = current_page + 1;
            rotation = f.rotation;
            fit_mode = f.fit;
            request_fit_page = f.fit == hb::pdf::FitMode::Page;
            request_fit_width = f.fit == hb::pdf::FitMode::Width;
            restore_view = f.fit == hb::pdf::FitMode::None;
            view_to_restore = f.view;
            break;
        }
        remember_file();
        show_toast("Opened " + utf8(p.filename()) + " (" + std::to_string(doc.page_count()) + " pages" +
                   (markups.empty() ? "" : ", " + std::to_string(markups.size()) + " editable markups") + ")");
        return true;
    }

    // Reloads a file that changed on disk. Unsaved work wins over the disk version of the same
    // markup; markups someone else added in the meantime are brought in.
    bool reload_file() {
        const auto p = doc.path();
        const bool had_unsaved = unsaved_changes;
        const bool was_in_place = save_in_place;
        name_markups();
        const auto mine = markups;
        const auto known = saved_uids;
        if (!open_file(p)) return false;
        save_in_place = save_in_place || was_in_place;
        if (had_unsaved) {
            markups = hb::pdf::merge_markups(mine, known, markups);
            for (auto& m : markups) m.id = next_markup_id++;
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

    void go_to_page(int idx, bool remember = true) {
        if (!doc.is_open()) return;
        const int clamped = std::clamp(idx, 0, std::max(0, doc.page_count() - 1));
        if (clamped != current_page) {
            if (remember && std::abs(clamped - current_page) > 1) remember_place(); // turning pages one by one is not a jump
            current_page = clamped;
            page_jump_input = clamped + 1;
            selected_markup_id = 0;
            dragging_create = dragging_move = dragging_resize = dragging_zoom = dragging_left_zoom = false;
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
        add_markup(std::move(item));
        selected_markup_id = markups.back().id;
        unsaved_changes = true;
        tool = ToolMode::Select;
        show_toast("Pasted at the scale of the sheet. Drag the blue corner to make it larger or smaller.", 7.0);
    }

    void clear_search() {
        search_matches.clear();
        searched_for.clear();
        active_match_idx = -1;
        searching = false;
    }

    void show_match(int idx) {
        if (search_matches.empty()) return;
        const int n = static_cast<int>(search_matches.size());
        const bool stepping = active_match_idx >= 0 && active_match_idx < n &&
                              search_matches[static_cast<std::size_t>(active_match_idx)].page_index == current_page;
        active_match_idx = (idx % n + n) % n;
        go_to_page(search_matches[static_cast<std::size_t>(active_match_idx)].page_index, !stepping); // Back leaves the results
        reveal_match = scroll_to_match = true;
    }

    void run_search() {
        clear_search();
        if (!doc.is_open() || search_buf[0] == '\0') return;
        searched_for = search_buf;
        search_next_page = 0;
        searching = true;
        continue_search();
    }

    // Searches the sheets read since the last call.
    void continue_search() {
        if (!searching) return;
        const int ready = text_pages_read;
        const bool had_any = !search_matches.empty();
        for (; search_next_page < ready && static_cast<int>(search_matches.size()) < kMaxMatches; ++search_next_page) {
            auto found = hb::pdf::find_in_page_text(page_text[static_cast<std::size_t>(search_next_page)], search_next_page, searched_for,
                                                    search_match_case, kMaxMatches - static_cast<int>(search_matches.size()));
            std::move(found.begin(), found.end(), std::back_inserter(search_matches));
        }
        if (!had_any && !search_matches.empty()) show_match(0);
        if (search_next_page >= doc.page_count() || static_cast<int>(search_matches.size()) >= kMaxMatches) searching = false;
    }
};

bool can_resize(hb::pdf::MarkupKind k) {
    using K = hb::pdf::MarkupKind;
    return k == K::StampPaste || k == K::BoxRect || k == K::RevisionCloud || k == K::Highlight || k == K::TextBox;
}

bool has_editable_text(hb::pdf::MarkupKind k) {
    using K = hb::pdf::MarkupKind;
    return k == K::TextBox || k == K::CommentNote || k == K::Callout;
}

// Fits a text box's rectangle to its text, with some room for the slightly different fonts of other viewers.
void fit_box_to_text(hb::pdf::MarkupItem& m) {
    const ImVec2 at100 = ImGui::GetFont()->CalcTextSizeA(100.0f, FLT_MAX, 0.0f, m.text.c_str());
    const auto lines = 1 + std::count(m.text.begin(), m.text.end(), '\n');
    m.rect = m.rect.normalized();
    m.rect.right = m.rect.left + at100.x * 0.01f * m.font_size * 1.12f + 6.0f;
    m.rect.bottom = m.rect.top - (static_cast<float>(lines) * 1.25f + 0.2f) * m.font_size;
}

// Where a markup is on screen, for selecting it and outlining it.
std::pair<ImVec2, ImVec2> markup_bounds(const hb::pdf::MarkupItem& m, float pw, float ph, ImVec2 origin, float zoom, int rot) {
    using K = hb::pdf::MarkupKind;
    ImVec2 mn(FLT_MAX, FLT_MAX), mx(-FLT_MAX, -FLT_MAX);
    auto add = [&](ImVec2 q) {
        mn = ImVec2(std::min(mn.x, q.x), std::min(mn.y, q.y));
        mx = ImVec2(std::max(mx.x, q.x), std::max(mx.y, q.y));
    };
    if ((m.kind == K::Freehand || m.kind == K::AreaPolygon) && !m.points.empty()) {
        for (const auto& [x, y] : m.points) add(pdf_to_screen(x, y, pw, ph, origin, zoom, rot));
        return {mn, mx};
    }
    add(pdf_to_screen(m.rect.left, m.rect.bottom, pw, ph, origin, zoom, rot));
    add(pdf_to_screen(m.rect.right, m.rect.top, pw, ph, origin, zoom, rot));
    if (m.kind == K::CommentNote) {
        mx = ImVec2(mn.x + 22.0f, mn.y + 22.0f);
    } else if (m.kind == K::TextBox) {
        const ImVec2 t = ImGui::GetFont()->CalcTextSizeA(std::max(10.0f, m.font_size * zoom), FLT_MAX, 0.0f, m.text.c_str());
        mx = ImVec2(mn.x + std::max(12.0f, t.x), mn.y + std::max(12.0f, t.y));
    } else if (m.kind == K::CountPin) {
        const ImVec2 c((mn.x + mx.x) * 0.5f, (mn.y + mx.y) * 0.5f);
        const float rad = std::max(10.0f, 11.0f * zoom);
        mn = ImVec2(c.x - rad, c.y - rad);
        mx = ImVec2(c.x + rad, c.y + rad);
    } else if (m.kind == K::Callout) {
        const ImVec2 tail = pdf_to_screen(m.rect.right, m.rect.top, pw, ph, origin, zoom, rot);
        const ImVec2 t = ImGui::GetFont()->CalcTextSizeA(std::max(11.0f, m.font_size * zoom), 260.0f, 0.0f, m.text.c_str());
        add(ImVec2(tail.x + 2.0f, tail.y - t.y * 0.5f - 3.0f));
        add(ImVec2(tail.x + t.x + 10.0f, tail.y + t.y * 0.5f + 3.0f));
    }
    return {mn, mx};
}

// Wrapped hover text; ImGui otherwise wraps a new tooltip to one letter per line.
void wrapped_tooltip(const char* text, const char* hint = nullptr) {
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
    ImGui::TextUnformatted(text);
    if (hint != nullptr) ImGui::TextDisabled("%s", hint);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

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
            // Made for the size on screen, once the view and the picture are at rest.
            const int full_w = m.stamp_bitmap->width, full_h = m.stamp_bitmap->height;
            const std::pair<int, int> size{std::clamp(static_cast<int>(std::lround(nr.width() * zoom)), 1, std::max(1, full_w)),
                                           std::clamp(static_cast<int>(std::lround(nr.height() * zoom)), 1, std::max(1, full_h))};
            const bool have = it != app.stamp_textures.end();
            const bool at_rest = zoom == app.zoom && !app.view_settling && !app.dragging_resize;
            if (!m.stamp_bitmap.empty() && (!have || (at_rest && app.stamp_sizes[m.id] != size))) {
                const auto smaller = hb::pdf::shrink_drawing(m.stamp_bitmap, size.first, size.second);
                if (SDL_Texture* t = create_texture_from_bitmap(renderer, smaller.empty() ? m.stamp_bitmap.get() : smaller)) {
                    if (have) app.retired_textures.push_back(it->second);
                    it = app.stamp_textures.insert_or_assign(m.id, t).first;
                    app.stamp_sizes[m.id] = size;
                }
            }
            if (it != app.stamp_textures.end() && it->second != nullptr) {
                auto corner = [&](float x, float y) { return pdf_to_screen(x, y, pw, ph, page_origin, zoom, rot); };
                dl->AddImageQuad(reinterpret_cast<ImTextureID>(it->second), corner(nr.left, nr.top), corner(nr.right, nr.top),
                                 corner(nr.right, nr.bottom), corner(nr.left, nr.bottom)); // turns with the sheet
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
                if (sw > 2.0f) dl->AddCircleFilled(b, sw * 0.5f, col); // rounds the joints of a thick pen
                if (sw > 2.0f && i == 1) dl->AddCircleFilled(a, sw * 0.5f, col);
            }
            break;
        case hb::pdf::MarkupKind::TextBox: {
            ImFont* font = ImGui::GetFont();
            const float px_font = std::max(10.0f, m.font_size * zoom);
            dl->AddText(font, px_font, mn, col, m.text.c_str());
            break;
        }
        case hb::pdf::MarkupKind::CommentNote: {
            const ImVec2 note_max(mn.x + 22.0f, mn.y + 22.0f);
            dl->AddRectFilled(mn, note_max, col, 3.0f);
            dl->AddRect(mn, note_max, IM_COL32(15, 23, 42, 220), 3.0f, 0, 1.5f);
            dl->AddText(ImVec2(mn.x + 7.0f, mn.y + 3.0f), IM_COL32(255, 255, 255, 255), "!");
            if (!m.text.empty() && ImGui::IsMouseHoveringRect(mn, note_max)) {
                wrapped_tooltip(m.text.c_str(), "Double-click with Pan or Select to edit");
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

    if (selected) {
        const auto [b0, b1] = markup_bounds(m, pw, ph, page_origin, zoom, rot);
        const float grow = can_resize(m.kind) && m.kind != hb::pdf::MarkupKind::TextBox ? 0.0f : 3.0f;
        const ImVec2 q(b1.x + grow, b1.y + grow);
        dl->AddRect(ImVec2(b0.x - grow, b0.y - grow), q, IM_COL32(59, 130, 246, 255), 0.0f, 0, 1.5f);
        if (can_resize(m.kind)) dl->AddRectFilled(ImVec2(q.x - 5, q.y - 5), ImVec2(q.x + 5, q.y + 5), IM_COL32(59, 130, 246, 255));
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
    app.wheel_scrolls = prefs.get_bool("wheel_scrolls", true);
    app.load_tool_chest(prefs.get_string("tool_chest"));
    app.show_links = prefs.get_bool("show_links", true);
    app.prefs_path = prefs_path;
    const int init_w = std::clamp(prefs.get_int("win_w", 1360), 1024, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 820), 680, 1600);

    // Parse CLI flags early so --screenshot can skip VSync & use software renderer.
    std::string screenshot_path;
    bool demo_verify = false;
    bool start_split = false;
    bool start_diff = false;
    std::string side_tab_arg;
    std::string zoom_arg;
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
        if (arg == "--zoom" && i + 1 < argc) { zoom_arg = argv[++i]; continue; } // page, width or a percentage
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
    app.export_view_pick.wake_event = wake_evt;
    app.renders.set_immediate(!screenshot_path.empty());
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
    if (screenshot_path.empty()) hb::ui::restore_window(window, prefs);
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

    if (screenshot_path.empty() && !demo_verify) {
        app.prefs = &prefs;
        app.load_recents();
        app.recovery = std::make_unique<hb::pdf::RecoveryFile>(prefs_path.parent_path() / "recovery");
        app.find_leftovers();
    }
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
        app.text_worker.join();
        app.run_search();
        app.reveal_match = false;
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
        pin.text = "1";
        app.markups.push_back(pin);
        app.unsaved_changes = true;
    }

    if (zoom_arg == "width") {
        app.request_fit_page = false;
        app.request_fit_width = true;
    } else if (const float pct = static_cast<float>(std::atof(zoom_arg.c_str())); pct > 0.0f) {
        app.request_zoom = hb::pdf::clamp_zoom(pct / 100.0f);
    }

    bool running = true;
    bool needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 8;
    int frame_counter = 0;

    while (running && !app.quit) {
        const bool has_toast = !app.toast_msg.empty() && ImGui::GetTime() < app.toast_until;
        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : ((idle_frames > 0 || has_toast || app.recovery_check)
                                       ? SDL_WaitEventTimeout(&ev, idle_frames > 0 ? 16 : has_toast ? 250 : 1000)
                                       : SDL_WaitEvent(&ev));
        if (!got_ev && has_toast) needs_redraw = true; // so it goes away by itself
        if (got_ev) {
            app.recovery_check = true;
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT || (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                                                  ev.window.windowID == SDL_GetWindowID(window))) {
                    app.leave_document(PdfAppState::Next::Close);
                    if (!app.quit && (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0) SDL_RestoreWindow(window);
                }
                else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                }
                else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data != nullptr) {
                    app.leave_document(PdfAppState::Next::OpenFile, fs_path_from_utf8(ev.drop.data));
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
            app.leave_document(PdfAppState::Next::OpenFile, fs_path_from_utf8(op));
            needs_redraw = true;
        }
        if (!app.open_next.empty()) {
            const auto file = std::exchange(app.open_next, {});
            app.open_file(file);
            needs_redraw = true;
        }
        if (app.restore_next >= 0) {
            app.restore_leftover(std::exchange(app.restore_next, -1));
            needs_redraw = true;
        }
        app.keep_recovery();
        if (std::string sp = take_pick(app.save_pick); !sp.empty() && app.doc.is_open()) {
            app.save_as_picked(sp);
            needs_redraw = true;
        }
        {
            std::lock_guard<std::mutex> lock(app.save_pick.mutex);
            if (std::exchange(app.save_pick.cancelled, false)) app.next = PdfAppState::Next::Nothing; // stay here
        }
        if (std::string fp = take_pick(app.save_flat_pick); !fp.empty() && app.doc.is_open()) {
            std::string err;
            app.show_toast(app.doc.save_copy(fs_path_from_utf8(fp), app.markups, &err, true)
                               ? ("Saved flattened copy: " + fp + (app.unsaved_changes ? "  -  your editable markups still need saving" : ""))
                               : ("Flatten save failed: " + err), 8.0);
            needs_redraw = true;
        }
        if (std::string cp = take_pick(app.compare_pick); !cp.empty()) {
            std::string err;
            if (app.compare_doc.open(fs_path_from_utf8(cp), &err, false)) {
                app.clear_caches();
                app.pinned_page = std::min(app.current_page, std::max(0, app.compare_doc.page_count() - 1));
                app.split_auto_pin = false;
                app.diff_overlay = true;
                app.split_view = false;
                app.request_fit_page = true;
                app.show_toast("Comparing against: " + utf8(fs_path_from_utf8(cp).filename()));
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
        if (std::string view_p = take_pick(app.export_view_pick); !view_p.empty() && app.doc.is_open()) {
            std::string err;
            app.show_toast(hb::pdf::export_view_pdf(app.parts_to_export, fs_path_from_utf8(view_p), &err)
                               ? ("Exported this view: " + view_p)
                               : ("Export failed: " + err));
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
            app.show_toast(hb::pdf::export_markups_markdown(app.markups, utf8(app.doc.path().filename()), fs_path_from_utf8(md_p))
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
            std::string def = utf8(app.doc.path().stem()) + "_merged.pdf";
            hb::ui::show_save_dialog(on_path_picked, &app.merge_save_pick, window, kPdfFilter, 2, def.c_str());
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
        app.collect_renders(renderer);
        if (app.doc.is_open()) app.read_title_blocks();
        app.continue_search();
        app.sync_counts();
        if (app.pending_page_step != 0) {
            const int before = app.current_page;
            app.go_to_page(app.current_page + app.pending_page_step);
            if (app.current_page != before) app.land_step = app.pending_page_step;
            app.pending_page_step = 0;
        }
        // Arrows belong to the document unless a menu, dialog or text box is using them.
        const bool popup_open = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        if (app.doc.is_open() && !io.WantTextInput && !popup_open) {
            for (const ImGuiKey k : {ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow, ImGuiKey_DownArrow,
                                     ImGuiKey_Home, ImGuiKey_End}) {
                ImGui::SetKeyOwner(k, ImHashStr("page_arrows")); // keeps them from also moving button focus
            }
            if (!io.KeyCtrl && !io.KeyAlt) {
                if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) app.go_to_page(app.current_page + 1);
                if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) app.go_to_page(app.current_page - 1);
                if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) app.request_scroll += 1.0f;
                if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) app.request_scroll -= 1.0f;
                if (ImGui::IsKeyPressed(ImGuiKey_Home)) app.go_to_page(0);
                if (ImGui::IsKeyPressed(ImGuiKey_End)) app.go_to_page(app.doc.page_count() - 1);
            }
        }
        if (app.doc.is_open() && !popup_open) {
            const bool alt = io.KeyAlt && !io.KeyCtrl && !io.WantTextInput;
            if ((alt && ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) || ImGui::IsMouseClicked(3)) app.step_history(app.places_back, app.places_forward);
            if ((alt && ImGui::IsKeyPressed(ImGuiKey_RightArrow)) || ImGui::IsMouseClicked(4)) app.step_history(app.places_forward, app.places_back);
        }
        if (!popup_open && io.KeyCtrl && !io.KeyAlt) { // these also work while the cursor is in a search box
            if (ImGui::IsKeyPressed(ImGuiKey_O, false)) app.choose_file(window);
            if (ImGui::IsKeyPressed(ImGuiKey_S, false)) app.save(window, io.KeyShift);
            if (ImGui::IsKeyPressed(ImGuiKey_F, false) && app.doc.is_open()) {
                app.show_sidebar = app.focus_search = true;
                app.force_side_tab = 1;
            }
        }
        if (!io.WantTextInput && !popup_open && app.doc.is_open()) {
            if (io.KeyCtrl && io.KeyShift && ImGui::IsKeyPressed(ImGuiKey_C, false)) {
                app.copy_view();
                needs_redraw = true;
            } else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_B, false)) {
                app.show_sidebar = !app.show_sidebar;
                needs_redraw = true;
            } else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Z) && app.undo()) {
                needs_redraw = true;
            } else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Y) && app.redo()) {
                needs_redraw = true;
            } else if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V) && !app.clip_bitmap.empty()) {
                app.paste_clipboard_at(app.page_w_pts * 0.25f, app.page_h_pts * 0.75f);
                needs_redraw = true;
            } else if (io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_Equal) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd))) {
                app.choose_zoom(app.zoom * 1.25f);
                needs_redraw = true;
            } else if (io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_Minus) || ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract))) {
                app.choose_zoom(app.zoom * 0.8f);
                needs_redraw = true;
            } else if (io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_0) || ImGui::IsKeyPressed(ImGuiKey_Keypad0))) {
                app.request_fit_page = true;
                needs_redraw = true;
            } else if (io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_1) || ImGui::IsKeyPressed(ImGuiKey_Keypad1))) {
                app.choose_zoom(1.0f);
                needs_redraw = true;
            } else if (io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_2) || ImGui::IsKeyPressed(ImGuiKey_Keypad2))) {
                app.request_fit_width = true;
                needs_redraw = true;
            } else if (!io.KeyCtrl && !io.KeyAlt && ImGui::IsKeyPressed(ImGuiKey_Z, false)) {
                app.toggle_zoom_area();
                needs_redraw = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_Escape) && app.tool == ToolMode::ZoomArea) {
                app.toggle_zoom_area();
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
                app.add_markup(std::move(item));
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
                                        ? (utf8(app.doc.path().filename()) + (app.unsaved_changes ? "  [Unsaved]" : ""))
                                        : (std::string("v") + hb::kVersion + "  -  Construction-Doc Viewer & Markup");
            hb::ui::draw_brand_header("PDF", sub.c_str(), hb::ui::kAccentPdf, app.portable, app.dark_theme);
        }

        // --- Main bar: files, sheets, zoom, comparing ---
        {
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f, 8.0f));
            ToolbarRow bar(needs_redraw);
            const float bar_w = ImGui::GetContentRegionAvail().x;

            bar.begin("files");
            if (ImGui::Button("Open")) app.choose_file(window);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Ctrl+O. Recent files are in the More menu.");
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::BeginDisabled(!app.doc.is_open());
            if (ImGui::Button(app.unsaved_changes ? "Save *###save" : "Save###save")) app.save(window, false);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) && app.doc.is_open()) {
                if (app.save_in_place) ImGui::SetTooltip("Ctrl+S. Saves into %s", utf8(app.doc.path().filename()).c_str());
                else ImGui::SetTooltip("Ctrl+S. The first time you choose a name, so the original stays unchanged.\n"
                                       "Markups stay editable here and in other PDF editors.");
            }
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::Button("More")) ImGui::OpenPopup("MoreMenu");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Copy or export the view, flatten, edit pages, compare files, settings");
            if (ImGui::BeginPopup("MoreMenu")) {
                if (ImGui::MenuItem("Save as...", "Ctrl+Shift+S")) app.save(window, true);
                if (ImGui::BeginMenu("Recent files", !app.recents.empty())) {
                    for (std::size_t i = 0; i < app.recents.size(); ++i) {
                        const auto& f = app.recents[i];
                        const auto file = fs_path_from_utf8(f.path);
                        ImGui::PushID(static_cast<int>(i));
                        if (ImGui::MenuItem(utf8(file.filename()).c_str())) app.leave_document(PdfAppState::Next::OpenFile, file);
                        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\nPage %d", f.path.c_str(), f.page + 1);
                        ImGui::PopID();
                    }
                    ImGui::Separator();
                    if (ImGui::MenuItem("Clear this list")) app.forget_files();
                    ImGui::EndMenu();
                }
                ImGui::Separator();
                ImGui::TextDisabled("Copy and export");
                if (ImGui::MenuItem("Copy this view", "Ctrl+Shift+C")) app.copy_view();
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Copies what you see, with markups, as a picture to paste elsewhere");
                if (ImGui::MenuItem("This view as PDF...", nullptr, false, !app.diff_in_view)) app.export_view(window);
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("%s", app.diff_in_view ? "Not available for Diff. Copying the view works."
                                                             : "Saves what you see, with markups, at the size of the sheet.\n"
                                                               "The rest of the sheet is cropped but stays in the file, hidden.");
                }
                if (ImGui::MenuItem("Whole sheet as PNG...")) {
                    static constexpr SDL_DialogFileFilter kPngFilter[] = {{"PNG image", "png"}, {"All files", "*"}};
                    std::string def = utf8(app.doc.path().stem()) + "_p" + std::to_string(app.current_page + 1) + ".png";
                    hb::ui::show_save_dialog(on_path_picked, &app.export_png_pick, window, kPngFilter, 2, def.c_str());
                }
                if (ImGui::MenuItem("Save flattened copy...")) {
                    static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                    std::string def = utf8(app.doc.path().stem()) + "_submittal_flat.pdf";
                    hb::ui::show_save_dialog(on_path_picked, &app.save_flat_pick, window, kPdfFilter, 2, def.c_str());
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Submittal Mode: burns all markups permanently into page content");
                ImGui::Separator();
                ImGui::TextDisabled("Document");
                if (ImGui::MenuItem("Extract or merge pages...")) app.open_pages_modal = true;
                if (ImGui::MenuItem("Compare with another PDF...", nullptr, false, !app.compare_doc.is_open())) {
                    static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                    SDL_ShowOpenFileDialog(on_path_picked, &app.compare_pick, window, kPdfFilter, 2, nullptr, false);
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Shows what changed between two revisions in red and blue");
                ImGui::Separator();
                ImGui::TextDisabled("Settings");
                if (ImGui::MenuItem("Side panel", "Ctrl+B", app.show_sidebar)) app.show_sidebar = !app.show_sidebar;
                if (ImGui::MenuItem("Mouse wheel scrolls", nullptr, app.wheel_scrolls)) app.wheel_scrolls = !app.wheel_scrolls;
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("On: the wheel scrolls, then turns the page. Ctrl+wheel zooms, Shift+wheel moves sideways.\n"
                                      "Off: the wheel zooms. Up and Down arrows scroll, then turn the page.");
                }
                ImGui::EndPopup();
            }
            ImGui::EndDisabled();
            bar.end();

            ImGui::BeginDisabled(!app.doc.is_open());
            // The sheet list takes the room the other groups leave.
            static float list_w = 200.0f;
            const float nav_rest = std::max(0.0f, ToolbarRow::width_of("sheets") - list_w);
            const float others = ToolbarRow::width_of("files") + ToolbarRow::width_of("zoom") + nav_rest + ToolbarRow::kGap * 2.0f + 2.0f;
            const float beside = ToolbarRow::width_of("compare") + ToolbarRow::kGap;
            float room = bar_w - others - beside;
            if (room < 130.0f) room = bar_w - others; // the last group goes to the next line

            bar.begin("sheets");
            list_w = std::floor(std::clamp(room, 130.0f, 420.0f));
            ImGui::PushStyleColor(ImGuiCol_Border, hb::ui::kHazardAmber);
            ImGui::PushFont(hb::ui::fonts().bold);
            ImGui::BeginDisabled(app.current_page <= 0);
            if (ImGui::Button("<##previous", ImVec2(40.0f, 0.0f))) app.go_to_page(app.current_page - 1);
            ImGui::EndDisabled();
            const bool on_previous = ImGui::IsItemHovered();
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::SetNextItemWidth(ImGui::CalcTextSize("0000").x + 22.0f);
            if (ImGui::InputInt("##pg", &app.page_jump_input, 0, 0,
                                ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)) {
                app.go_to_page(app.page_jump_input - 1);
            }
            const bool on_number = ImGui::IsItemHovered();
            ImGui::SameLine(0.0f, 5.0f);
            ImGui::AlignTextToFramePadding();
            ImGui::Text("/ %d", app.doc.page_count());
            ImGui::SameLine(0.0f, 5.0f);
            ImGui::BeginDisabled(app.current_page + 1 >= app.doc.page_count());
            if (ImGui::Button(">##next", ImVec2(40.0f, 0.0f))) app.go_to_page(app.current_page + 1);
            ImGui::EndDisabled();
            const bool on_next = ImGui::IsItemHovered();
            ImGui::PopFont();
            if (on_previous) ImGui::SetTooltip("Previous sheet (Left arrow or Page Up)");
            if (on_number) ImGui::SetTooltip("Type a page number and press Enter");
            if (on_next) ImGui::SetTooltip("Next sheet (Right arrow or Page Down)");
            ImGui::SameLine(0.0f, 4.0f);
            if (app.doc.is_open()) {
                int chosen = app.current_page;
                if (app.sheet_picker("##sheet_list", chosen, list_w, false)) app.go_to_page(chosen);
            } else {
                ImGui::Button("No sheets yet", ImVec2(list_w, 0.0f));
            }
            ImGui::PopStyleColor();
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::BeginDisabled(app.places_back.empty());
            if (ImGui::Button("Back")) app.step_history(app.places_back, app.places_forward);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Return to where you were before the last jump (Alt+Left). Alt+Right goes forward again.");
            }
            bar.end();

            bar.begin("zoom");
            if (ImGui::Button("-##zoom_out")) app.choose_zoom(app.zoom * 0.8f);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Zoom out (Ctrl+-)");
            ImGui::SameLine(0.0f, 3.0f);
            char zoom_lbl[32];
            std::snprintf(zoom_lbl, sizeof(zoom_lbl), "%d%%##zoom_menu", static_cast<int>(std::round(app.zoom * 100.0f)));
            if (ImGui::Button(zoom_lbl, ImVec2(ImGui::CalcTextSize("3200%").x + ImGui::GetStyle().FramePadding.x * 2.0f, 0.0f))) {
                ImGui::OpenPopup("ZoomMenu");
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Choose or type a zoom level");
            if (ImGui::BeginPopup("ZoomMenu")) {
                static int typed_zoom = 100;
                if (ImGui::IsWindowAppearing()) {
                    typed_zoom = static_cast<int>(std::round(app.zoom * 100.0f));
                    ImGui::SetKeyboardFocusHere();
                }
                ImGui::SetNextItemWidth(80.0f);
                if (ImGui::InputInt("%##typed_zoom", &typed_zoom, 0, 0,
                                    ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll) && typed_zoom > 0) {
                    app.choose_zoom(static_cast<float>(typed_zoom) / 100.0f);
                    ImGui::CloseCurrentPopup();
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Fit Page", "Ctrl+0", app.fit_mode == hb::pdf::FitMode::Page)) app.request_fit_page = true;
                if (ImGui::MenuItem("Fit Width", "Ctrl+2", app.fit_mode == hb::pdf::FitMode::Width)) app.request_fit_width = true;
                ImGui::Separator();
                for (const int pct : {25, 50, 75, 100, 150, 200, 400, 800, 1600}) {
                    char item[16];
                    std::snprintf(item, sizeof(item), "%d%%", pct);
                    if (ImGui::MenuItem(item, pct == 100 ? "Ctrl+1" : nullptr)) app.choose_zoom(static_cast<float>(pct) / 100.0f);
                }
                ImGui::EndPopup();
            }
            ImGui::SameLine(0.0f, 3.0f);
            if (ImGui::Button("+##zoom_in")) app.choose_zoom(app.zoom * 1.25f);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Zoom in (Ctrl++)");
            auto view_btn = [](const char* label, bool active, const char* tip) {
                ImGui::SameLine(0.0f, 3.0f);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kAccentPdf);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.08f, 0.12f, 1.0f));
                }
                const bool clicked = ImGui::Button(label);
                if (active) ImGui::PopStyleColor(2);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip);
                return clicked;
            };
            if (view_btn("Fit Page", app.fit_mode == hb::pdf::FitMode::Page, "Show the whole sheet (Ctrl+0)")) app.request_fit_page = true;
            if (view_btn("Fit Width", app.fit_mode == hb::pdf::FitMode::Width, "Fill the window width (Ctrl+2)")) app.request_fit_width = true;
            if (view_btn("Zoom Area", app.tool == ToolMode::ZoomArea,
                         "Drag a box to fill the window with it, or click to zoom in (Z)")) app.toggle_zoom_area();
            ImGui::SameLine(0.0f, 3.0f);
            if (ImGui::Button("Rotate")) { app.rotation = (app.rotation + 1) % 4; app.request_fit_page = true; }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Rotate the view (does not change the file)");
            bar.end();

            auto side_by_side_button = [&] {
                const bool on = app.split_view;
                if (on) {
                    ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
                }
                if (ImGui::Button("Side by Side")) {
                    app.split_view = !on;
                    app.request_fit_page = true;
                    if (!on) {
                        app.diff_overlay = false;
                        if (app.pinned_page < 0) {
                            app.pinned_page = app.current_page;
                            app.split_auto_pin = true;
                        }
                        app.show_toast("Choose each sheet from the list above it, or right-click a sheet in the panel.", 8.0);
                        app.open_right_picker = app.pinned_page == app.current_page && !app.compare_doc.is_open();
                    } else if (app.split_auto_pin && !app.compare_doc.is_open()) {
                        app.pinned_page = -1;
                        app.split_auto_pin = false;
                    }
                }
                if (on) ImGui::PopStyleColor(2);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Show two sheets next to each other.\nYou can also right-click a sheet in Bookmarks, Search or Thumbs.");
            };
            bar.begin("compare");
            side_by_side_button();
            ImGui::SameLine(0.0f, 4.0f);
            if (app.pinned_page < 0) {
                if (ImGui::Button("Pin Page")) {
                    app.pinned_page = app.current_page;
                    app.pinned_zoom = app.zoom;
                    app.pinned_pan_x = app.pan_x;
                    app.pinned_pan_y = app.pan_y;
                    app.show_toast("Pinned Page " + std::to_string(app.pinned_page + 1) +
                                   " - go to another page, then use Flip, Side by Side or Diff.");
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Keep this sheet at hand, then go to another one to flip between them or compare them");
            } else {
                char pin_lbl[32];
                std::snprintf(pin_lbl, sizeof(pin_lbl), "Unpin P.%d", app.pinned_page + 1);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.62f, 0.34f, 0.12f, 1.0f));
                if (ImGui::Button(pin_lbl)) {
                    app.pinned_page = -1;
                    app.split_auto_pin = false;
                    app.split_view = false;
                    app.diff_overlay = false;
                }
                ImGui::PopStyleColor();
                ImGui::SameLine(0.0f, 4.0f);
                if (ImGui::Button("Flip")) app.flip_with_pinned();
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Quickly swap active and pinned pages (Tab key)");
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
            if (app.compare_doc.is_open()) {
                ImGui::SameLine(0.0f, 4.0f);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.58f, 0.24f, 0.62f, 1.0f));
                if (ImGui::Button("Close Comparison")) {
                    app.compare_doc.close();
                    app.clear_caches();
                    app.pinned_page = -1;
                    app.diff_overlay = app.split_view = false;
                }
                ImGui::PopStyleColor();
            }
            bar.end();
            if (app.disk_changed_banner) {
                bar.begin("reload");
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
                bar.end();
            }
            ImGui::EndDisabled();
            ImGui::PopStyleVar();
        }
        ImGui::Separator();

        // --- Tools, by type ---
        {
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f, 3.0f)); // as compact_button()
            ToolbarRow tools(needs_redraw);
            bool first = true; // in its group
            auto tool_btn = [&](const char* label, ToolMode m, const char* tip) {
                if (!first) ImGui::SameLine(0.0f, 3.0f);
                first = false;
                const bool active = (app.tool == m);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kAccentPdf);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.08f, 0.12f, 1.0f));
                }
                if (hb::ui::compact_button(label)) app.tool = m;
                if (active) ImGui::PopStyleColor(2);
                if (ImGui::IsItemHovered() && tip != nullptr) ImGui::SetTooltip("%s", tip);
            };
            tools.begin("move");
            tool_btn("Pan", ToolMode::Pan, "Drag to pan");
            tool_btn("Select", ToolMode::Select, "Select, move, or resize pasted sections & markups");
            ImGui::SameLine(0.0f, 3.0f);
            const bool links_on = app.show_links;
            if (links_on) {
                ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
            }
            if (hb::ui::compact_button("Links")) app.show_links = !app.show_links;
            if (links_on) ImGui::PopStyleColor(2);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Mark references to other sheets, such as 3/M5.01.\nClick one with Pan or Select to open that sheet.");
            }
            tools.end();
            tools.begin("copy");
            first = true;
            tool_btn("Copy Area", ToolMode::CopySection, "Drag box to copy a high-DPI section snapshot");
            tool_btn("Copy Text", ToolMode::CopyText, "Drag box to copy selectable text to clipboard");
            ImGui::BeginDisabled(app.clip_bitmap.empty());
            tool_btn("Paste", ToolMode::PasteSection, "Click on any page (or Ctrl+V) to paste copied section");
            ImGui::EndDisabled();
            tools.end();
            tools.begin("notes");
            first = true;
            tool_btn("Text", ToolMode::AddText, "Add editable text box");
            tool_btn("Comment", ToolMode::Comment, "Drop sticky-note comment");
            tool_btn("Callout", ToolMode::Callout, "Drag leader arrow & enter callout note");
            ImGui::SameLine(0.0f, 3.0f);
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
                        // Sized for the sheet, in the middle of what is on screen.
                        st.font_size = std::clamp(std::max(app.page_w_pts, app.page_h_pts) * 0.015f, 14.0f, 72.0f);
                        st.color_rgba = kPalette[app.color_idx].rgba;
                        st.text = s;
                        const auto [cx, cy] = screen_to_pdf(ImVec2(app.fit_canvas_w * 0.5f, app.fit_canvas_h * 0.5f),
                                                            app.page_w_pts, app.page_h_pts, ImVec2(app.pan_x, app.pan_y),
                                                            app.zoom, app.rotation);
                        st.rect = hb::pdf::PdfRect{std::clamp(cx, 0.0f, app.page_w_pts), 0.0f, 0.0f,
                                                   std::clamp(cy, 0.0f, app.page_h_pts)};
                        st.rect.right = st.rect.left;
                        st.rect.bottom = st.rect.top;
                        fit_box_to_text(st);
                        app.add_markup(std::move(st));
                        app.selected_markup_id = app.markups.back().id;
                        app.tool = ToolMode::Select;
                        app.unsaved_changes = true;
                        app.show_toast(std::string("Placed stamp: ") + s + " - drag it into place, or drag its corner to resize");
                    }
                }
                ImGui::EndPopup();
            }
            tools.end();
            tools.begin("shapes");
            first = true;
            tool_btn("Highlight", ToolMode::Highlight, "Drag translucent highlight");
            tool_btn("Cloud", ToolMode::Cloud, "Draw scalloped revision cloud");
            tool_btn("Box", ToolMode::Box, "Draw redline box");
            tool_btn("Arrow", ToolMode::Arrow, "Draw callout arrow (hold Shift for 45-deg snap)");
            tool_btn("Pen", ToolMode::Freehand, "Freehand redline pen");
            tools.end();
            tools.begin("measuring");
            first = true;
            tool_btn("Measure", ToolMode::Measure, "Drag to measure (hold Shift for 45-deg snap)");
            tool_btn("Area", ToolMode::Area, "Click polygon vertices, right-click or Enter to finish Area/Perimeter");
            tool_btn("Count", ToolMode::Count, "Click to drop numbered takeoff pins. Name counts and start new ones at the end of the toolbar");
            tool_btn("Calibrate", ToolMode::Calibrate, "Drag across a known dimension to calibrate scale");
            ImGui::SameLine(0.0f, 3.0f);
            static constexpr const char* kScaleNames[] = {"1/8\"=1'", "1/4\"=1'", "1/2\"=1'", "1\"=10'", "1\"=20'", "1:50", "1:100"};
            static constexpr float kScalePts[] = {9.0f, 18.0f, 36.0f, 7.2f, 3.6f, 56.6929f, 28.3465f};
            static constexpr bool kScaleMetric[] = {false, false, false, false, false, true, true};
            ImGui::SetNextItemWidth(92.0f);
            if (ImGui::Combo("##preset_sc", &app.scale_preset_idx, kScaleNames, 7)) {
                app.pts_per_unit = kScalePts[app.scale_preset_idx];
                app.measure_metric = kScaleMetric[app.scale_preset_idx];
                app.show_toast(std::string("Scale set to ") + kScaleNames[app.scale_preset_idx]);
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drawing scale used for measuring. Use Calibrate if the scale is not listed.");
            tools.end();

            // Colour, size and history
            tools.begin("style");
            for (int ci = 0; ci < static_cast<int>(std::size(kPalette)); ++ci) {
                ImGui::PushID(ci);
                const bool sel = (app.color_idx == ci);
                const ImVec4 col = ImGui::ColorConvertU32ToFloat4(rgba_to_imu32(kPalette[ci].rgba));
                if (ImGui::ColorButton(kPalette[ci].name, col, ImGuiColorEditFlags_NoTooltip, ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight()))) {
                    app.color_idx = ci;
                    if (auto* c = app.find_count(app.active_count); c != nullptr && app.tool == ToolMode::Count) {
                        if (c->total > 0) {
                            app.push_undo();
                            app.unsaved_changes = true;
                        }
                        c->color = kPalette[ci].rgba;
                        for (auto& m : app.markups) {
                            if (m.kind == hb::pdf::MarkupKind::CountPin && m.group == c->name) m.color_rgba = c->color;
                        }
                    }
                }
                if (sel) {
                    ImGui::GetWindowDrawList()->AddRect(
                        ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), IM_COL32(255, 255, 255, 255), 2.0f, 0, 2.0f);
                }
                ImGui::PopID();
                ImGui::SameLine(0.0f, 3.0f);
            }
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::SetNextItemWidth(96.0f); // widened so thumb never overlaps label text
            if (app.tool == ToolMode::AddText) {
                ImGui::SliderFloat("##fs", &app.font_size, 8.0f, 48.0f, "%.0f pt");
            } else {
                ImGui::SliderFloat("##sw", &app.stroke_width, 1.0f, 12.0f, "%.1f px");
            }
            tools.end();
            tools.begin("history");
            ImGui::BeginDisabled(app.undo_stack.empty());
            if (hb::ui::compact_button("Undo")) app.undo();
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 3.0f);
            ImGui::BeginDisabled(app.redo_stack.empty());
            if (hb::ui::compact_button("Redo")) app.redo();
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 3.0f);
            ImGui::BeginDisabled(app.selected_markup_id == 0);
            if (hb::ui::compact_button("Delete")) app.erase_markup(app.selected_markup_id);
            ImGui::EndDisabled();
            tools.end();
            tools.begin("chest");
            if (hb::ui::compact_button("Tool Chest")) ImGui::OpenPopup("ToolChestPopup");
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Your ready-made markups: a tool with its color and size, in one click");
            if (ImGui::BeginPopup("ToolChestPopup")) {
                auto swatch = [](const char* id, int color) {
                    const float size = ImGui::GetTextLineHeight();
                    ImGui::ColorButton(id, ImGui::ColorConvertU32ToFloat4(rgba_to_imu32(kPalette[color].rgba)),
                                       ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoInputs, ImVec2(size, size));
                };
                bool changed = false;
                int remove = -1;
                if (ImGui::BeginTable("##presets", 4, ImGuiTableFlags_SizingFixedFit)) {
                    ImGui::TableSetupColumn("##color");
                    ImGui::TableSetupColumn("##name", ImGuiTableColumnFlags_WidthFixed, 190.0f);
                    ImGui::TableSetupColumn("##tool", ImGuiTableColumnFlags_WidthFixed, 80.0f);
                    ImGui::TableSetupColumn("##remove");
                    for (int pi = 0; pi < static_cast<int>(app.tool_chest.size()); ++pi) {
                        const auto& pr = app.tool_chest[static_cast<std::size_t>(pi)];
                        ImGui::PushID(pi);
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        swatch("##c", pr.color_idx);
                        ImGui::TableNextColumn();
                        if (ImGui::Selectable(pr.name.c_str(), false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap)) {
                            app.tool = static_cast<ToolMode>(pr.tool_mode);
                            app.color_idx = pr.color_idx;
                            app.stroke_width = pr.stroke_width;
                            app.font_size = pr.font_size;
                            app.show_toast(pr.name + ": " + PdfAppState::preset_tool_name(pr.tool_mode) + " tool is ready to use");
                        }
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%s", PdfAppState::preset_tool_name(pr.tool_mode));
                        ImGui::TableNextColumn();
                        if (ImGui::SmallButton("x")) remove = pi;
                        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Remove from the Tool Chest");
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                if (app.tool_chest.empty()) ImGui::TextDisabled("Nothing here yet.");
                if (remove >= 0) {
                    app.tool_chest.erase(app.tool_chest.begin() + remove);
                    changed = true;
                }
                ImGui::Separator();
                if (const char* current = PdfAppState::preset_tool_name(static_cast<int>(app.tool)); current != nullptr) {
                    ImGui::TextDisabled("Add what you are using now:");
                    ImGui::SameLine();
                    swatch("##now", app.color_idx);
                    ImGui::SameLine();
                    ImGui::TextUnformatted(current);
                    ImGui::SetNextItemWidth(230.0f);
                    bool add = ImGui::InputTextWithHint("##new_preset", "Name it, e.g. Duct conflict", app.new_preset_buf,
                                                        sizeof(app.new_preset_buf), ImGuiInputTextFlags_EnterReturnsTrue);
                    ImGui::SameLine();
                    ImGui::BeginDisabled(app.new_preset_buf[0] == '\0');
                    add |= hb::ui::compact_button("Add");
                    ImGui::EndDisabled();
                    if (add && app.new_preset_buf[0] != '\0') {
                        app.tool_chest.push_back(PdfAppState::ToolPreset{
                            app.new_preset_buf, static_cast<int>(app.tool), app.color_idx, app.stroke_width, app.font_size});
                        app.new_preset_buf[0] = '\0';
                        changed = true;
                    }
                } else {
                    ImGui::TextDisabled("To add your own, first choose a markup tool,\nits color and size, then come back here.");
                }
                if (hb::ui::compact_button("Restore the supplied set")) {
                    for (auto& t : PdfAppState::default_tool_chest()) {
                        const bool have = std::any_of(app.tool_chest.begin(), app.tool_chest.end(),
                                                      [&](const auto& known) { return known.name == t.name; });
                        if (!have) app.tool_chest.push_back(std::move(t));
                    }
                    changed = true;
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Brings back removed ones and keeps your own");
                if (changed && screenshot_path.empty()) {
                    app.change_prefs([&](hb::Prefs& p) { p.set_string("tool_chest", app.tool_chest_text()); });
                }
                ImGui::EndPopup();
            }
            tools.end();
            if (app.tool == ToolMode::Count) {
                auto use_color = [&](std::uint32_t rgba) {
                    for (int ci = 0; ci < static_cast<int>(std::size(kPalette)); ++ci) {
                        if (kPalette[ci].rgba == rgba) app.color_idx = ci;
                    }
                };
                tools.begin("counts");
                auto* active = app.find_count(app.active_count);
                char preview[128];
                if (active != nullptr) std::snprintf(preview, sizeof(preview), "%s: %d", active->name.c_str(), active->total);
                else std::snprintf(preview, sizeof(preview), "Click the sheet to count");
                ImGui::SetNextItemWidth(210.0f);
                if (ImGui::BeginCombo("##counts", preview)) {
                    for (const auto& c : app.counts) {
                        ImGui::PushID(c.name.c_str());
                        ImGui::ColorButton("##c", ImGui::ColorConvertU32ToFloat4(rgba_to_imu32(c.color)),
                                           ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoInputs, ImVec2(14, 14));
                        ImGui::SameLine();
                        char row[160];
                        std::snprintf(row, sizeof(row), "%s: %d (%d on this sheet)", c.name.c_str(), c.total, c.on_page);
                        if (ImGui::Selectable(row, c.name == app.active_count)) {
                            app.active_count = c.name;
                            use_color(c.color);
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndCombo();
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("The count that new pins are added to");
                ImGui::SameLine(0.0f, 4.0f);
                if (hb::ui::compact_button("+ New Count")) {
                    // The next colour no count is using yet; white is left out.
                    const int usable = static_cast<int>(std::size(kPalette)) - 1;
                    int pick = (app.color_idx + 1) % usable;
                    for (int i = 0; i < usable; ++i) {
                        const int ci = (app.color_idx + 1 + i) % usable;
                        if (std::none_of(app.counts.begin(), app.counts.end(),
                                         [&](const auto& c) { return c.color == kPalette[ci].rgba; })) {
                            pick = ci;
                            break;
                        }
                    }
                    app.color_idx = pick;
                    app.start_count(kPalette[pick].rgba);
                    app.count_name_buf[0] = '\0';
                    ImGui::OpenPopup("NameCount");
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Start another count with its own name, colour and numbering");
                ImGui::SameLine(0.0f, 4.0f);
                ImGui::BeginDisabled(app.find_count(app.active_count) == nullptr);
                if (hb::ui::compact_button("Rename")) {
                    std::snprintf(app.count_name_buf, sizeof(app.count_name_buf), "%s", app.active_count.c_str());
                    ImGui::OpenPopup("NameCount");
                }
                ImGui::EndDisabled();
                if (ImGui::BeginPopup("NameCount")) {
                    ImGui::TextUnformatted("What are you counting?");
                    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
                    ImGui::SetNextItemWidth(230.0f);
                    const bool enter = ImGui::InputTextWithHint("##count_name", app.active_count.c_str(), app.count_name_buf,
                                                                sizeof(app.count_name_buf), ImGuiInputTextFlags_EnterReturnsTrue);
                    ImGui::SameLine();
                    if (ImGui::Button("OK") || enter) {
                        if (app.count_name_buf[0] == '\0' || app.rename_count(app.count_name_buf)) ImGui::CloseCurrentPopup();
                        else app.show_toast("There is already a count with that name.");
                    }
                    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) ImGui::CloseCurrentPopup(); // keeps the suggested name
                    ImGui::EndPopup();
                }
                tools.end();
            }
            ImGui::PopStyleVar();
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
                            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\nRight-click for side by side", lbl);
                            app.sheet_menu(b.page_index);
                            ImGui::PopID();
                        }
                        ImGui::Separator();
                    }
                    ImGui::TextDisabled("Document Outline");
                    if (app.outline_bookmarks.empty()) {
                        ImGui::TextDisabled("No embedded outline.");
                    } else {
                        ImGui::SetNextItemWidth(-1.0f);
                        ImGui::InputTextWithHint("##outline_filter", "Filter sheets, e.g. piping level 2", app.outline_filter_buf,
                                                 sizeof(app.outline_filter_buf));
                        ImGui::BeginChild("##outline_list", ImVec2(0.0f, std::max(200.0f, ImGui::GetContentRegionAvail().y)));
                        for (int i = 0; i < static_cast<int>(app.outline_bookmarks.size()); ++i) {
                            const auto& b = app.outline_bookmarks[i];
                            if (!name_matches(b.title, app.outline_filter_buf)) continue;
                            ImGui::PushID(10000 + i);
                            if (b.depth > 0) ImGui::Indent(static_cast<float>(b.depth) * 12.0f);
                            char lbl[220];
                            std::snprintf(lbl, sizeof(lbl), "%s (P.%d)", b.title.c_str(), b.page_index + 1);
                            if (ImGui::Selectable(lbl, b.page_index == app.current_page)) app.go_to_page(b.page_index);
                            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\nRight-click for side by side", lbl); // long sheet names are cut off
                            app.sheet_menu(b.page_index);
                            if (b.depth > 0) ImGui::Unindent(static_cast<float>(b.depth) * 12.0f);
                            ImGui::PopID();
                        }
                        ImGui::EndChild();
                    }
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Search", nullptr, app.force_side_tab == 1 ? ImGuiTabItemFlags_SetSelected : 0)) {
                    if (app.force_side_tab == 1) app.force_side_tab = -1;
                    ImGui::SetNextItemWidth(-64.0f);
                    if (std::exchange(app.focus_search, false)) ImGui::SetKeyboardFocusHere();
                    const bool enter = ImGui::InputTextWithHint(
                        "##find", "Search text...", app.search_buf, sizeof(app.search_buf),
                        ImGuiInputTextFlags_EnterReturnsTrue);
                    if (enter) ImGui::SetKeyboardFocusHere(-1); // Enter again goes to the next match
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!app.doc.is_open());
                    if (ImGui::Button("Find") || enter) {
                        if (enter && !app.search_matches.empty() && app.searched_for == app.search_buf) app.show_match(app.active_match_idx + 1);
                        else app.run_search();
                    }
                    if (ImGui::Checkbox("Match case", &app.search_match_case) && !app.searched_for.empty()) app.run_search();
                    if (!app.search_matches.empty()) {
                        ImGui::SameLine();
                        if (hb::ui::compact_button("<")) app.show_match(app.active_match_idx - 1);
                        ImGui::SameLine();
                        if (hb::ui::compact_button(">")) app.show_match(app.active_match_idx + 1);
                    }
                    ImGui::EndDisabled();

                    std::vector<int> rows; // a sheet's heading is -(page + 1), a match is its index
                    int sheets = 0, active_row = 0;
                    for (int i = 0; i < static_cast<int>(app.search_matches.size()); ++i) {
                        const int pg = app.search_matches[i].page_index;
                        if (i == 0 || pg != app.search_matches[i - 1].page_index) {
                            rows.push_back(-(pg + 1));
                            ++sheets;
                        }
                        if (i == app.active_match_idx) active_row = static_cast<int>(rows.size());
                        rows.push_back(i);
                    }
                    if (!app.search_matches.empty()) {
                        ImGui::TextDisabled("%d of %zu%s on %d sheet%s", app.active_match_idx + 1, app.search_matches.size(),
                                            static_cast<int>(app.search_matches.size()) >= PdfAppState::kMaxMatches ? "+" : "",
                                            sheets, sheets == 1 ? "" : "s");
                    }
                    if (app.searching) {
                        ImGui::TextDisabled("Reading sheet %d of %d...", std::min(app.search_next_page + 1, app.doc.page_count()), app.doc.page_count());
                    } else if (!app.searched_for.empty()) {
                        if (app.search_matches.empty()) ImGui::TextDisabled("No matches.");
                        const int blank = app.text_pages_read == app.doc.page_count() ? app.pages_without_text.load() : 0;
                        if (blank > 0) {
                            ImGui::PushTextWrapPos(0.0f);
                            ImGui::TextDisabled("%d sheet%s no text to search (scanned, or lettering saved as lines).", blank,
                                                blank == 1 ? " has" : "s have");
                            ImGui::PopTextWrapPos();
                        }
                    }
                    ImGui::Separator();

                    ImGui::BeginChild("##search_list", ImVec2(0.0f, std::max(120.0f, ImGui::GetContentRegionAvail().y)));
                    if (app.scroll_to_match) {
                        const float row_h = ImGui::GetTextLineHeightWithSpacing(), y = static_cast<float>(active_row) * row_h;
                        if (y < ImGui::GetScrollY() + row_h || y > ImGui::GetScrollY() + ImGui::GetWindowHeight() - row_h * 2.0f) {
                            ImGui::SetScrollY(std::max(0.0f, y - ImGui::GetWindowHeight() * 0.3f));
                        }
                        app.scroll_to_match = false;
                    }
                    int clicked = -1;
                    ImGuiListClipper clipper;
                    clipper.Begin(static_cast<int>(rows.size()), ImGui::GetTextLineHeightWithSpacing());
                    while (clipper.Step()) {
                        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                            ImGui::PushID(row);
                            if (rows[row] < 0) {
                                const int pg = -rows[row] - 1;
                                const std::string name = app.sheet_label(pg);
                                ImGui::PushStyleColor(ImGuiCol_Text, hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme));
                                if (ImGui::Selectable(name.c_str())) clicked = rows[row + 1];
                                ImGui::PopStyleColor();
                                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\nRight-click for side by side", name.c_str());
                                app.sheet_menu(pg);
                            } else {
                                const auto& m = app.search_matches[rows[row]];
                                ImGui::Indent(10.0f);
                                if (ImGui::Selectable("##match", rows[row] == app.active_match_idx)) clicked = rows[row];
                                if (ImGui::IsItemHovered()) wrapped_tooltip(m.snippet.c_str());
                                app.sheet_menu(m.page_index);
                                ImGui::SameLine(0.0f, 0.0f);
                                ImGui::TextUnformatted(m.snippet.c_str());
                                ImGui::Unindent(10.0f);
                            }
                            ImGui::PopID();
                        }
                    }
                    ImGui::EndChild();
                    if (clicked >= 0) app.show_match(clicked);
                    ImGui::EndTabItem();
                }

                if (ImGui::BeginTabItem("Markups", nullptr, app.force_side_tab == 2 ? ImGuiTabItemFlags_SetSelected : 0)) {
                    if (app.force_side_tab == 2) app.force_side_tab = -1;
                    ImGui::SetNextItemWidth(-1.0f);
                    ImGui::InputTextWithHint("##mk_filter", "Filter markups...", app.markup_filter_buf, sizeof(app.markup_filter_buf));
                    ImGui::BeginDisabled(app.markups.empty());
                    if (hb::ui::compact_button("Export CSV")) {
                        static constexpr SDL_DialogFileFilter kCsv[] = {{"CSV files", "csv"}, {"All files", "*"}};
                        std::string def = (app.doc.is_open() ? utf8(app.doc.path().stem()) : std::string("doc")) + "_markups.csv";
                        hb::ui::show_save_dialog(on_path_picked, &app.export_csv_pick, window, kCsv, 2, def.c_str());
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    if (hb::ui::compact_button("Export MD")) {
                        static constexpr SDL_DialogFileFilter kMd[] = {{"Markdown", "md"}, {"All files", "*"}};
                        std::string def = (app.doc.is_open() ? utf8(app.doc.path().stem()) : std::string("doc")) + "_markups.md";
                        hb::ui::show_save_dialog(on_path_picked, &app.export_md_pick, window, kMd, 2, def.c_str());
                    }
                    ImGui::EndDisabled();

                    for (const auto& c : app.counts) {
                        ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "%s: %d", c.name.c_str(), c.total);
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
                            const std::string preview = !m.group.empty() ? (" - " + m.group + " #" + m.text)
                                                : m.text.empty() ? std::string() : (" - " + m.text);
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
                            static char buf[16384];
                            std::snprintf(buf, sizeof(buf), "%s", sel->text.c_str());
                            if (ImGui::InputTextMultiline("##sel_txt", buf, sizeof(buf), ImVec2(-1.0f, 140.0f))) {
                                sel->text = buf;
                                if (sel->kind == hb::pdf::MarkupKind::TextBox) fit_box_to_text(*sel);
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
                        ImGui::BeginChild("##thumb_list", ImVec2(0.0f, std::max(200.0f, ImGui::GetContentRegionAvail().y)));
                        bool asked = false;
                        const bool just_shown = app.thumbs_last_frame < ImGui::GetFrameCount() - 1;
                        app.thumbs_last_frame = ImGui::GetFrameCount();
                        const float draw_w = std::min(210.0f, std::max(80.0f, ImGui::GetContentRegionAvail().x - 12.0f));
                        const ImVec2 pad = ImGui::GetStyle().FramePadding;
                        for (int pi = 0; pi < total; ++pi) {
                            float pw = 612.0f, ph = 792.0f;
                            app.doc.page_size_pts(pi, pw, ph);
                            const float draw_h = draw_w * ph / std::max(1.0f, pw);
                            const ImVec2 box(draw_w + pad.x * 2.0f, draw_h + pad.y * 2.0f);
                            ImGui::PushID(4000 + pi);
                            const bool is_cur = (pi == app.current_page);
                            auto it = app.thumb_textures.find(pi);
                            if (it == app.thumb_textures.end() && !asked && ImGui::IsRectVisible(box)) {
                                // One at a time, always for what is in view now; the next follows when it is done.
                                app.renders.request(hb::pdf::RenderSlot::Thumb, {&app.doc, pi, 0, std::clamp(210.0f / std::max(1.0f, pw), 0.02f, 0.5f)});
                                asked = true;
                            }
                            bool clicked = false;
                            if (it != app.thumb_textures.end() && it->second != nullptr) {
                                if (is_cur) ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
                                clicked = ImGui::ImageButton("##th", (ImTextureID)(uintptr_t)it->second, ImVec2(draw_w, draw_h));
                                if (is_cur) ImGui::PopStyleColor();
                            } else {
                                clicked = ImGui::Button("##th", box);
                            }
                            if (clicked) app.go_to_page(pi);
                            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\nRight-click for side by side", app.sheet_label(pi).c_str());
                            app.sheet_menu(pi);
                            if (just_shown && is_cur) ImGui::SetScrollHereY(0.3f);
                            ImGui::TextColored(is_cur ? hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme)
                                                      : hb::ui::muted_fg(app.dark_theme), "%s", app.sheet_label(pi).c_str());
                            ImGui::Spacing();
                            ImGui::PopID();
                        }
                        if (!asked) app.renders.cancel(hb::pdf::RenderSlot::Thumb);
                        ImGui::EndChild();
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
        app.pinned_settling = false;
        const bool show_split = app.doc.is_open() && app.split_view && app.pinned_page >= 0;
        const bool show_diff = app.doc.is_open() && app.diff_overlay && app.pinned_page >= 0;
        const float active_pane_w = show_split ? (area_w * 0.5f - 4.0f) : area_w;

        // Left Split Pane: Pinned / External Compare Sheet
        const hb::pdf::PdfDocument& ref_doc = app.compare_doc.is_open() ? app.compare_doc : app.doc;
        const int ref_page = app.compare_doc.is_open()
                                 ? std::min(app.current_page, std::max(0, app.compare_doc.page_count() - 1))
                                 : app.pinned_page;
        app.parts_in_view.clear();
        app.diff_in_view = show_diff;
        if (show_split) {
            ImGui::BeginChild("PinnedPane", ImVec2(active_pane_w, body_h), true,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            if (app.compare_doc.is_open()) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(ImVec4(0.95f, 0.56f, 0.98f, 1.0f), "COMPARE: %s P.%d",
                                   utf8(app.compare_doc.path().filename()).c_str(), ref_page + 1);
            } else {
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "LEFT");
                ImGui::SameLine(0.0f, 6.0f);
                int left_page = app.pinned_page + 1;
                bool turned = ImGui::Button("<") ? (--left_page, true) : false;
                ImGui::SameLine(0.0f, 3.0f);
                const float beside_picker = ImGui::GetFrameHeight() * 2.0f + ImGui::CalcTextSize("Move together").x + 40.0f;
                int chosen = app.pinned_page;
                if (app.sheet_picker("##left_sheet", chosen, std::max(90.0f, ImGui::GetContentRegionAvail().x - beside_picker), false)) {
                    left_page = chosen + 1;
                    turned = true;
                }
                ImGui::SameLine(0.0f, 3.0f);
                if (ImGui::Button(">")) { ++left_page; turned = true; }
                if (turned) app.pinned_page = std::clamp(left_page - 1, 0, app.doc.page_count() - 1);
            }
            ImGui::SameLine(0.0f, 12.0f);
            if (ImGui::Checkbox("Move together", &app.sync_split_pan) && !app.sync_split_pan) {
                app.pinned_zoom = app.zoom; // carry on from the same place
                app.pinned_pan_x = app.pan_x;
                app.pinned_pan_y = app.pan_y;
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Pan and zoom both sheets at once");

            const ImVec2 p_cpos = ImGui::GetCursorScreenPos();
            const ImVec2 p_csz = ImGui::GetContentRegionAvail();
            ref_doc.page_size_pts(ref_page, app.pinned_w_pts, app.pinned_h_pts);
            const float pdw = (app.rotation == 1 || app.rotation == 3) ? app.pinned_h_pts : app.pinned_w_pts;
            const float pdh = (app.rotation == 1 || app.rotation == 3) ? app.pinned_w_pts : app.pinned_h_pts;

            if (app.request_fit_page && pdw > 0 && pdh > 0) {
                const auto pv = hb::pdf::fit_page(pdw, pdh, p_csz.x, p_csz.y);
                app.pinned_zoom = pv.zoom;
                app.pinned_pan_x = pv.pan_x;
                app.pinned_pan_y = pv.pan_y;
            }
            // The mouse works on this side too: the wheel, dragging and Zoom Area.
            ImGui::InvisibleButton("##left_hit", ImVec2(std::max(1.0f, p_csz.x), std::max(1.0f, p_csz.y)),
                                   ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
            if (app.tool == ToolMode::ZoomArea && ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                app.dragging_left_zoom = true;
                app.zoom_drag_start = ImVec2(io.MousePos.x - p_cpos.x, io.MousePos.y - p_cpos.y);
            }
            const bool zooming_area = app.dragging_left_zoom;
            {
                hb::pdf::ViewState v = app.sync_split_pan ? app.view()
                                                          : hb::pdf::ViewState{app.pinned_zoom, app.pinned_pan_x, app.pinned_pan_y};
                if (zooming_area) {
                    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                        const float ex = io.MousePos.x - p_cpos.x, ey = io.MousePos.y - p_cpos.y;
                        const ImVec2 from = app.zoom_drag_start;
                        const bool click = std::fabs(ex - from.x) < 6.0f && std::fabs(ey - from.y) < 6.0f;
                        v = click ? hb::pdf::zoom_about(v, v.zoom * 2.0f, ex, ey)
                                  : hb::pdf::zoom_to_area(v, from.x, from.y, ex, ey, p_csz.x, p_csz.y);
                        if (app.sync_split_pan) app.fit_mode = hb::pdf::FitMode::None;
                        app.toggle_zoom_area(); // back to the tool that was in use
                    }
                } else if (ImGui::IsItemActive()) {
                    v.pan_x += io.MouseDelta.x;
                    v.pan_y += io.MouseDelta.y;
                }
                if (ImGui::IsItemHovered()) {
                    const float notch = p_csz.y * 0.16f;
                    const float sideways = io.KeyShift ? io.MouseWheel : io.MouseWheelH;
                    if (!io.KeyCtrl && sideways != 0.0f) {
                        v.pan_x += sideways * notch;
                    } else if (io.MouseWheel != 0.0f && (io.KeyCtrl || !app.wheel_scrolls)) {
                        v = hb::pdf::zoom_about(v, v.zoom * std::pow(1.15f, std::clamp(io.MouseWheel, -4.0f, 4.0f)),
                                                io.MousePos.x - p_cpos.x, io.MousePos.y - p_cpos.y);
                        if (app.sync_split_pan) app.fit_mode = hb::pdf::FitMode::None;
                    } else if (io.MouseWheel != 0.0f) {
                        if (app.sync_split_pan) app.request_scroll -= io.MouseWheel;
                        else hb::pdf::scroll_page(v, -io.MouseWheel * notch, pdh, p_csz.y);
                    }
                }
                if (app.sync_split_pan) {
                    app.set_view(v);
                } else {
                    v = hb::pdf::keep_visible(v, pdw, pdh, p_csz.x, p_csz.y);
                    app.pinned_zoom = v.zoom;
                    app.pinned_pan_x = v.pan_x;
                    app.pinned_pan_y = v.pan_y;
                }
            }
            const float uzoom = app.sync_split_pan ? app.zoom : app.pinned_zoom;
            const float upx = app.sync_split_pan ? app.pan_x : app.pinned_pan_x;
            const float upy = app.sync_split_pan ? app.pan_y : app.pinned_pan_y;
            const hb::pdf::ViewState left_view{uzoom, upx, upy};
            if (left_view.zoom != app.pinned_last_view.zoom || left_view.pan_x != app.pinned_last_view.pan_x ||
                left_view.pan_y != app.pinned_last_view.pan_y) {
                app.pinned_last_view = left_view;
                app.pinned_view_change = ImGui::GetTime();
            }
            const bool left_settled = !screenshot_path.empty() || ImGui::GetTime() - app.pinned_view_change > 0.12;
            app.pinned_settling = !left_settled;
            const ImVec2 po(p_cpos.x + upx, p_cpos.y + upy);
            const ImVec2 pe(po.x + pdw * uzoom, po.y + pdh * uzoom);
            ImDrawList* pdl = ImGui::GetWindowDrawList();
            const ImVec2 left_end(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x, ImGui::GetWindowPos().y + ImGui::GetWindowSize().y);
            pdl->PushClipRect(ImVec2(ImGui::GetWindowPos().x, p_cpos.y), left_end, true); // keeps the sheet off the controls
            app.draw_sheet(pdl, ref_doc, ref_page, pdw, pdh, po, left_view, p_csz, left_settled, true);
            app.note_view(ref_doc, ref_page, app.pinned_w_pts, app.pinned_h_pts, po, uzoom, p_cpos, p_csz);
            pdl->AddRect(po, pe, IM_COL32(245, 158, 11, 200), 0.0f, 0, 2.0f);
            if (!app.compare_doc.is_open()) {
                const auto* link = app.draw_links(pdl, ref_page, app.pinned_w_pts, app.pinned_h_pts, po, uzoom, ImGui::IsItemHovered());
                app.link_menu(link);
                if (link != nullptr && !zooming_area && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && io.MouseDragMaxDistanceSqr[0] < 16.0f) {
                    app.pinned_page = link->target_page;
                }
                for (const auto& m : app.markups) {
                    if (m.page_index == ref_page) {
                        draw_markup_on_canvas(app, renderer, pdl, m, false, app.pinned_w_pts, app.pinned_h_pts, po, uzoom, app.rotation);
                    }
                }
            }
            if (app.dragging_left_zoom) {
                const ImVec2 from(p_cpos.x + app.zoom_drag_start.x, p_cpos.y + app.zoom_drag_start.y);
                const ImVec2 mn(std::min(from.x, io.MousePos.x), std::min(from.y, io.MousePos.y));
                const ImVec2 mx(std::max(from.x, io.MousePos.x), std::max(from.y, io.MousePos.y));
                pdl->AddRectFilled(mn, mx, IM_COL32(59, 130, 246, 40));
                pdl->AddRect(mn, mx, IM_COL32(37, 99, 235, 255), 0.0f, 0, 2.0f);
            }
            pdl->PopClipRect();
            ImGui::EndChild();
            ImGui::SameLine();
        }

        // Right / Main Active Pane
        ImGui::BeginChild("PdfCanvas", ImVec2(0.0f, body_h), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        {
            if (show_split) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "RIGHT");
                ImGui::SameLine(0.0f, 6.0f);
                if (ImGui::Button("<")) app.go_to_page(app.current_page - 1);
                ImGui::SameLine(0.0f, 3.0f);
                int chosen = app.current_page;
                if (app.sheet_picker("##right_sheet", chosen, std::max(90.0f, ImGui::GetContentRegionAvail().x - ImGui::GetFrameHeight() - 12.0f),
                                     app.open_right_picker)) app.go_to_page(chosen);
                app.open_right_picker = false;
                ImGui::SameLine(0.0f, 3.0f);
                if (ImGui::Button(">")) app.go_to_page(app.current_page + 1);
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
                if (!app.recents.empty()) {
                    ImGui::SetCursorPos(ImVec2(24.0f, 68.0f));
                    ImGui::TextUnformatted("Recent files");
                    std::string forget;
                    for (std::size_t i = 0; i < app.recents.size(); ++i) {
                        const auto& f = app.recents[i];
                        const auto file = fs_path_from_utf8(f.path);
                        ImGui::PushID(static_cast<int>(i));
                        ImGui::SetCursorPosX(24.0f);
                        const ImVec2 at = ImGui::GetCursorScreenPos();
                        const float row_h = ImGui::GetTextLineHeight() * 2.0f + 14.0f;
                        const float row_w = std::max(120.0f, std::min(ImGui::GetWindowWidth() - 48.0f, 720.0f));
                        if (ImGui::Selectable("##recent", false, 0, ImVec2(row_w, row_h))) {
                            app.leave_document(PdfAppState::Next::OpenFile, file);
                        }
                        if (ImGui::BeginPopupContextItem("recent_menu")) {
                            if (ImGui::MenuItem("Remove from this list")) forget = f.path;
                            ImGui::EndPopup();
                        }
                        ImDrawList* row = ImGui::GetWindowDrawList();
                        row->PushClipRect(at, ImVec2(at.x + row_w, at.y + row_h), true);
                        const std::string name = utf8(file.filename()) + "   (page " + std::to_string(f.page + 1) + ")";
                        row->AddText(ImVec2(at.x + 8.0f, at.y + 5.0f), ImGui::GetColorU32(ImGuiCol_Text), name.c_str());
                        row->AddText(ImVec2(at.x + 8.0f, at.y + 8.0f + ImGui::GetTextLineHeight()),
                                     ImGui::GetColorU32(ImGuiCol_TextDisabled), utf8(file.parent_path()).c_str());
                        row->PopClipRect();
                        ImGui::PopID();
                    }
                    if (!forget.empty()) app.forget_files(forget);
                    ImGui::SetCursorPosX(24.0f);
                    if (ImGui::Button("Clear this list")) app.forget_files();
                }
            } else {
                app.doc.page_size_pts(app.current_page, app.page_w_pts, app.page_h_pts);
                const float disp_w_pts = (app.rotation == 1 || app.rotation == 3) ? app.page_h_pts : app.page_w_pts;
                const float disp_h_pts = (app.rotation == 1 || app.rotation == 3) ? app.page_w_pts : app.page_h_pts;

                if (disp_w_pts > 0.0f && disp_h_pts > 0.0f && canvas_sz.x > 60.0f && canvas_sz.y > 60.0f) {
                    if (app.request_fit_page) app.fit_mode = hb::pdf::FitMode::Page;
                    else if (app.request_fit_width) app.fit_mode = hb::pdf::FitMode::Width;
                    const bool new_page = app.fit_for_page != app.current_page || app.fit_w != disp_w_pts || app.fit_h != disp_h_pts;
                    const bool new_size = app.fit_canvas_w != canvas_sz.x || app.fit_canvas_h != canvas_sz.y;
                    const bool requested = app.request_fit_page || app.request_fit_width;
                    if (app.fit_mode == hb::pdf::FitMode::Page && (requested || new_page || new_size)) {
                        app.set_view(hb::pdf::fit_page(disp_w_pts, disp_h_pts, canvas_sz.x, canvas_sz.y));
                    } else if (app.fit_mode == hb::pdf::FitMode::Width && (requested || new_page || new_size)) {
                        auto v = hb::pdf::fit_width(disp_w_pts, disp_h_pts, canvas_sz.x, canvas_sz.y);
                        // Resizing the window keeps the reading position; a new page starts at the top.
                        if (!requested && !new_page && app.pan_y < 0.0f) v.pan_y = app.pan_y * v.zoom / app.zoom;
                        app.set_view(v);
                    }
                    if (app.fit_mode == hb::pdf::FitMode::None && (app.fit_w != disp_w_pts || app.fit_h != disp_h_pts)) {
                        app.set_view(hb::pdf::settle_on_page(app.view(), disp_w_pts, disp_h_pts, canvas_sz.x, canvas_sz.y));
                    }
                    app.fit_for_page = app.current_page;
                    app.fit_w = disp_w_pts;
                    app.fit_h = disp_h_pts;
                    app.fit_canvas_w = canvas_sz.x;
                    app.fit_canvas_h = canvas_sz.y;
                    app.request_fit_page = app.request_fit_width = false;
                    if (app.request_zoom > 0.0f) {
                        app.set_view(hb::pdf::zoom_about(app.view(), app.request_zoom, canvas_sz.x * 0.5f, canvas_sz.y * 0.5f));
                        app.fit_mode = hb::pdf::FitMode::None;
                        app.request_zoom = 0.0f;
                    }
                    if (app.reveal_match && app.active_match_idx >= 0 &&
                        app.active_match_idx < static_cast<int>(app.search_matches.size())) {
                        const auto& m = app.search_matches[static_cast<std::size_t>(app.active_match_idx)];
                        if (m.page_index == app.current_page && !m.boxes.empty()) {
                            const auto& b = m.boxes.front();
                            const float letter = std::max(1.0f, std::min(b.width(), b.height()));
                            // Small lettering on a whole-sheet view gets zoomed in to a readable size.
                            const float z = letter * app.zoom < 9.0f ? std::min(16.0f / letter, 8.0f) : app.zoom;
                            const ImVec2 at = pdf_to_screen((b.left + b.right) * 0.5f, (b.top + b.bottom) * 0.5f, app.page_w_pts,
                                                            app.page_h_pts, ImVec2(0, 0), z, app.rotation);
                            const float sx = app.pan_x + at.x, sy = app.pan_y + at.y;
                            if (z != app.zoom || sx < 60.0f || sy < 60.0f || sx > canvas_sz.x - 60.0f || sy > canvas_sz.y - 60.0f) {
                                app.set_view({z, canvas_sz.x * 0.5f - at.x, canvas_sz.y * 0.5f - at.y});
                                app.fit_mode = hb::pdf::FitMode::None;
                            }
                        }
                    }
                    app.reveal_match = false;
                    if (app.restore_view) {
                        app.set_view(app.view_to_restore);
                        app.restore_view = false;
                    }
                    if (app.reveal_spot) {
                        // A detail's title sits below its drawing, so it goes low in the view.
                        const bool title = app.spot_size > 0.0f;
                        const float z = title && app.spot_size * app.zoom < 16.0f ? std::min(24.0f / app.spot_size, 6.0f) : app.zoom;
                        const ImVec2 at = pdf_to_screen(app.spot_x, app.spot_y, app.page_w_pts, app.page_h_pts, ImVec2(0, 0), z, app.rotation);
                        app.set_view({z, canvas_sz.x * (title ? 0.3f : 0.05f) - at.x, canvas_sz.y * (title ? 0.75f : 0.05f) - at.y});
                        app.fit_mode = hb::pdf::FitMode::None;
                        app.reveal_spot = false;
                    }
                    if (app.land_step != 0) {
                        app.pan_y = hb::pdf::landing_pan_y(app.zoom, app.land_step, disp_h_pts, canvas_sz.y);
                        app.land_step = 0;
                    }
                    app.set_view(hb::pdf::keep_visible(app.view(), disp_w_pts, disp_h_pts, canvas_sz.x, canvas_sz.y));
                }

                const auto cur_view = app.view();
                if (cur_view.zoom != app.last_view.zoom || cur_view.pan_x != app.last_view.pan_x ||
                    cur_view.pan_y != app.last_view.pan_y) {
                    app.last_view = cur_view;
                    app.last_view_change = ImGui::GetTime();
                }
                const bool settled = !screenshot_path.empty() || ImGui::GetTime() - app.last_view_change > 0.12;
                app.view_settling = !settled;

                // The whole-page image has a size limit, so past that zoom it need not be redrawn.
                const float page_zoom = std::min(app.zoom, hb::pdf::PdfDocument::kMaxPagePixels /
                                                               std::max(1.0f, std::max(disp_w_pts, disp_h_pts)));
                bool diff_ready = false;
                if (show_diff) {
                    const hb::pdf::RenderJob wanted{&ref_doc, ref_page, app.rotation, page_zoom, 0, 0, 0, 0, &app.doc, app.current_page};
                    auto same_size = app.diff_job;
                    same_size.zoom = wanted.zoom;
                    diff_ready = app.diff_tex != nullptr && same_size == wanted;
                    if (app.diff_job != wanted && (settled || !diff_ready)) app.renders.request(hb::pdf::RenderSlot::Diff, wanted);
                }

                ImGui::InvisibleButton("##canvas_hit", canvas_sz,
                                       ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
                const bool canvas_hovered = ImGui::IsItemHovered();

                const bool wheel_zooms = !app.wheel_scrolls || io.KeyCtrl;
                const float notch_px = canvas_sz.y * 0.16f;
                if (canvas_hovered && !io.KeyCtrl) {
                    const float sideways = io.KeyShift ? io.MouseWheel : io.MouseWheelH;
                    if (sideways != 0.0f) {
                        app.pan_x += sideways * notch_px;
                        app.view_settling = true;
                    } else if (!wheel_zooms) {
                        app.request_scroll -= io.MouseWheel;
                    }
                }
                if (app.request_scroll != 0.0f) {
                    auto v = app.view();
                    const int step = hb::pdf::scroll_page(v, app.request_scroll * notch_px, disp_h_pts, canvas_sz.y);
                    app.set_view(v);
                    const bool drawing = app.dragging_create || app.dragging_move || app.dragging_resize ||
                                         app.dragging_zoom || app.dragging_pan || !app.area_draft_pts.empty();
                    if (step == 0 || drawing || ImGui::GetTime() - app.last_page_turn < 0.2) {
                        app.edge_scroll = 0.0f; // the pause stops a fast spin from skipping sheets
                    } else {
                        if (app.edge_scroll * step < 0.0f) app.edge_scroll = 0.0f;
                        app.edge_scroll += app.request_scroll;
                        if (std::fabs(app.edge_scroll) >= 0.99f) {
                            app.pending_page_step = step;
                            app.edge_scroll = 0.0f;
                            app.last_page_turn = ImGui::GetTime();
                        }
                    }
                    app.request_scroll = 0.0f;
                    app.view_settling = true; // draws another frame, which also applies the page turn
                }
                if (canvas_hovered && wheel_zooms && io.MouseWheel != 0.0f && !io.KeyShift) {
                    app.set_view(hb::pdf::zoom_about(app.view(), app.zoom * std::pow(1.15f, std::clamp(io.MouseWheel, -4.0f, 4.0f)),
                                                     io.MousePos.x - canvas_pos.x, io.MousePos.y - canvas_pos.y));
                    app.fit_mode = hb::pdf::FitMode::None;
                    app.view_settling = true;
                }

                const ImVec2 page_origin(canvas_pos.x + app.pan_x, canvas_pos.y + app.pan_y);
                const ImVec2 page_end(page_origin.x + disp_w_pts * app.zoom, page_origin.y + disp_h_pts * app.zoom);
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 pane = ImGui::GetWindowPos(), pane_sz = ImGui::GetWindowSize();
                const float clip_top = show_split || show_diff ? canvas_pos.y : pane.y;
                dl->PushClipRect(ImVec2(pane.x, clip_top), ImVec2(pane.x + pane_sz.x, pane.y + pane_sz.y), true);

                dl->AddRectFilled(ImVec2(page_origin.x + 4, page_origin.y + 4),
                                  ImVec2(page_end.x + 4, page_end.y + 4), IM_COL32(0, 0, 0, 80));
                if (diff_ready) {
                    dl->AddImage(reinterpret_cast<ImTextureID>(app.diff_tex), page_origin, page_end);
                } else if (show_diff) {
                    dl->AddRectFilled(page_origin, page_end, IM_COL32_WHITE);
                } else {
                    app.draw_sheet(dl, app.doc, app.current_page, disp_w_pts, disp_h_pts, page_origin, app.view(), canvas_sz, settled, false);
                    const auto* shown = app.images.find(&app.doc, app.current_page, app.rotation);
                    const int next = app.current_page + 1;
                    if (settled && screenshot_path.empty() && next < app.doc.page_count() && shown != nullptr && shown->is_for(page_zoom)) {
                        const auto* ahead = app.images.find(&app.doc, next, app.rotation); // so turning the page is instant
                        if (ahead == nullptr) app.renders.request(hb::pdf::RenderSlot::Ahead, {&app.doc, next, app.rotation, page_zoom});
                    }
                }
                if (show_diff) app.note_view(ref_doc, ref_page, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, canvas_pos, canvas_sz);
                app.note_view(app.doc, app.current_page, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, canvas_pos, canvas_sz);
                dl->AddRect(page_origin, page_end, IM_COL32(90, 100, 115, 180));

                const hb::pdf::SheetLink* link = nullptr;
                if (!show_diff) {
                    link = app.draw_links(dl, app.current_page, app.page_w_pts, app.page_h_pts, page_origin, app.zoom,
                                          canvas_hovered && (app.tool == ToolMode::Pan || app.tool == ToolMode::Select));
                    if (app.spot_page == app.current_page && ImGui::GetTime() < app.spot_until) {
                        const ImVec2 at = pdf_to_screen(app.spot_x, app.spot_y, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        dl->AddCircle(at, std::max(18.0f, app.spot_size * app.zoom), IM_COL32(234, 88, 12, 240), 0, 3.0f);
                    }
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

                dl->PopClipRect();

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
                    app.add_markup(std::move(item));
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

                if (app.dragging_zoom) {
                    const ImVec2 s0(canvas_pos.x + app.zoom_drag_start.x, canvas_pos.y + app.zoom_drag_start.y);
                    const ImVec2 mn(std::min(s0.x, io.MousePos.x), std::min(s0.y, io.MousePos.y));
                    const ImVec2 mx(std::max(s0.x, io.MousePos.x), std::max(s0.y, io.MousePos.y));
                    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                        dl->AddRectFilled(mn, mx, IM_COL32(59, 130, 246, 40));
                        dl->AddRect(mn, mx, IM_COL32(37, 99, 235, 255), 0.0f, 0, 2.0f);
                    } else {
                        const float ex = io.MousePos.x - canvas_pos.x, ey = io.MousePos.y - canvas_pos.y;
                        if (mx.x - mn.x < 6.0f && mx.y - mn.y < 6.0f) {
                            app.set_view(hb::pdf::zoom_about(app.view(), app.zoom * 2.0f, ex, ey));
                        } else {
                            app.set_view(hb::pdf::zoom_to_area(app.view(), app.zoom_drag_start.x, app.zoom_drag_start.y,
                                                               ex, ey, canvas_sz.x, canvas_sz.y));
                        }
                        app.fit_mode = hb::pdf::FitMode::None;
                        app.toggle_zoom_area(); // back to the tool that was in use
                        app.view_settling = true;
                    }
                }

                auto bounds_of = [&](const hb::pdf::MarkupItem& m) {
                    return markup_bounds(m, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                };
                auto topmost_at = [&](ImVec2 at, bool only_text) -> hb::pdf::MarkupItem* {
                    for (auto it = app.markups.rbegin(); it != app.markups.rend(); ++it) {
                        if (it->page_index != app.current_page || (only_text && !has_editable_text(it->kind))) continue;
                        const auto [b0, b1] = bounds_of(*it);
                        if (at.x >= b0.x - 5 && at.x <= b1.x + 5 && at.y >= b0.y - 5 && at.y <= b1.y + 5) return &*it;
                    }
                    return nullptr;
                };
                if (link != nullptr && topmost_at(io.MousePos, false) != nullptr) link = nullptr; // markups on top come first
                app.link_menu(link);
                if (link == nullptr && canvas_hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
                    (app.tool == ToolMode::Pan || app.tool == ToolMode::Select)) {
                    ImGui::OpenPopup("##view_menu");
                }
                if (ImGui::BeginPopup("##view_menu")) {
                    if (ImGui::MenuItem("Copy this view", "Ctrl+Shift+C")) app.copy_view();
                    if (ImGui::MenuItem("Export this view as PDF...", nullptr, false, !show_diff)) app.export_view(window);
                    ImGui::EndPopup();
                }
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    app.link_pressed = link != nullptr;
                    if (link != nullptr) app.pressed_link = *link;
                }
                if (ImGui::IsMouseReleased(ImGuiMouseButton_Left) && app.link_pressed) {
                    app.link_pressed = false;
                    if (link != nullptr && link->target_page == app.pressed_link.target_page && io.MouseDragMaxDistanceSqr[0] < 16.0f) {
                        app.follow_link(*link);
                        app.view_settling = true; // draws the new sheet right away
                    }
                }
                hb::pdf::MarkupItem* to_edit = nullptr;
                if (canvas_hovered && !show_diff && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) &&
                    (app.tool == ToolMode::Select || app.tool == ToolMode::Pan)) {
                    to_edit = topmost_at(io.MousePos, true);
                }
                if (to_edit != nullptr) {
                    app.edit_text(*to_edit, false);
                } else if (canvas_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    if (app.tool == ToolMode::ZoomArea) {
                        app.dragging_zoom = true;
                        app.zoom_drag_start = ImVec2(io.MousePos.x - canvas_pos.x, io.MousePos.y - canvas_pos.y);
                    } else if (app.tool == ToolMode::Pan || show_diff) {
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
                        if (app.find_count(app.active_count) == nullptr) app.start_count(kPalette[app.color_idx].rgba);
                        auto& count = *app.find_count(app.active_count);
                        pin.group = count.name;
                        pin.color_rgba = count.color;
                        pin.text = std::to_string(count.last_number + 1);
                        app.add_markup(std::move(pin));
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
                        app.add_markup(item);
                        app.edit_text(item, true);
                        app.unsaved_changes = true;
                    } else if (app.tool == ToolMode::Select) {
                        app.dragging_move = app.dragging_resize = false;
                        auto* sel = app.find_markup(app.selected_markup_id);
                        if (sel != nullptr && sel->page_index == app.current_page && can_resize(sel->kind)) {
                            const auto [b0, b1] = bounds_of(*sel);
                            if (std::hypot(io.MousePos.x - b1.x, io.MousePos.y - b1.y) <= 12.0f) {
                                app.dragging_resize = true;
                                app.drag_corner = b0;
                                app.drag_orig_rect = sel->rect;
                                app.drag_orig_font = sel->font_size;
                                app.drag_orig_w = std::max(1.0f, b1.x - b0.x);
                            }
                        }
                        if (!app.dragging_resize) {
                            sel = topmost_at(io.MousePos, false);
                            app.selected_markup_id = sel != nullptr ? sel->id : 0;
                            app.dragging_move = sel != nullptr;
                            if (sel != nullptr) {
                                app.drag_orig_rect = sel->rect;
                                app.drag_orig_points = sel->points;
                            }
                        }
                        app.drag_start_px = pdf_x;
                        app.drag_start_py = pdf_y;
                        app.drag_needs_undo = true;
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

                // A drag starts once the mouse has really moved, so a plain click changes nothing.
                const bool dragged = !app.drag_needs_undo || ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f);
                if ((app.dragging_move || app.dragging_resize) && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    app.dragging_move = app.dragging_resize = false;
                }
                if ((app.dragging_move || app.dragging_resize) && dragged && app.find_markup(app.selected_markup_id) != nullptr) {
                    if (app.drag_needs_undo) app.push_undo();
                    app.drag_needs_undo = false;
                    app.unsaved_changes = true;
                    auto& sel = *app.find_markup(app.selected_markup_id);
                    if (app.dragging_move) {
                        const float dx = pdf_x - app.drag_start_px, dy = pdf_y - app.drag_start_py;
                        const auto& o = app.drag_orig_rect;
                        sel.rect = hb::pdf::PdfRect{o.left + dx, o.bottom + dy, o.right + dx, o.top + dy};
                        sel.points = app.drag_orig_points;
                        for (auto& [x, y] : sel.points) { x += dx; y += dy; }
                    } else if (sel.kind == hb::pdf::MarkupKind::TextBox) {
                        // Text grows with its box, and the opposite corner stays where it is at any rotation.
                        sel.font_size = std::clamp(app.drag_orig_font * (io.MousePos.x - app.drag_corner.x) / app.drag_orig_w, 6.0f, 300.0f);
                        fit_box_to_text(sel);
                        const ImVec2 now = bounds_of(sel).first;
                        const auto [ax, ay] = screen_to_pdf(app.drag_corner, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        const auto [bx, by] = screen_to_pdf(now, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        sel.rect = hb::pdf::PdfRect{sel.rect.left + ax - bx, sel.rect.bottom + ay - by,
                                                    sel.rect.right + ax - bx, sel.rect.top + ay - by};
                    } else {
                        ImVec2 to(std::max(io.MousePos.x, app.drag_corner.x + 8.0f), std::max(io.MousePos.y, app.drag_corner.y + 8.0f));
                        if (sel.kind == hb::pdf::MarkupKind::StampPaste && !io.KeyShift) { // keeps its proportions
                            const auto o = app.drag_orig_rect.normalized();
                            const bool sideways = app.rotation % 2 != 0;
                            const float w = std::max(1.0f, sideways ? o.height() : o.width()), h = std::max(1.0f, sideways ? o.width() : o.height());
                            const float k = std::max((to.x - app.drag_corner.x) / w, (to.y - app.drag_corner.y) / h);
                            to = ImVec2(app.drag_corner.x + w * k, app.drag_corner.y + h * k);
                        }
                        const auto [ax, ay] = screen_to_pdf(app.drag_corner, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        const auto [bx, by] = screen_to_pdf(to, app.page_w_pts, app.page_h_pts, page_origin, app.zoom, app.rotation);
                        sel.rect = hb::pdf::PdfRect{ax, ay, bx, by}.normalized();
                    }
                }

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
                            app.active_draft.id = app.next_markup_id++;
                            app.add_markup(std::move(app.active_draft));
                            app.selected_markup_id = app.markups.back().id;
                            app.edit_text(app.markups.back(), true);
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
                            app.add_markup(std::move(app.active_draft));
                            app.selected_markup_id = app.markups.back().id;
                            app.unsaved_changes = true;
                        } else if (seg_len >= 2.0f || nr.width() >= 2.0f || nr.height() >= 2.0f) {
                            app.active_draft.id = app.next_markup_id++;
                            app.add_markup(std::move(app.active_draft));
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
            ImGui::OpenPopup("Set scale");
            app.open_cal_modal = false;
        }
        if (ImGui::BeginPopupModal("Set scale", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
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
            ImGui::OpenPopup("Extract or merge pages");
            app.open_pages_modal = false;
        }
        if (ImGui::BeginPopupModal("Extract or merge pages", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Current document: %d page%s", app.doc.page_count(), app.doc.page_count() == 1 ? "" : "s");
            ImGui::Separator();
            ImGui::TextUnformatted("Extract sheet range (e.g. \"1\" or \"1,3-5\"):");
            ImGui::SetNextItemWidth(220.0f);
            ImGui::InputText("##range", app.extract_range_buf, sizeof(app.extract_range_buf));
            if (ImGui::Button("Extract to PDF...")) {
                static constexpr SDL_DialogFileFilter kPdfFilter[] = {{"PDF files", "pdf"}, {"All files", "*"}};
                std::string def = utf8(app.doc.path().stem()) + "_extracted.pdf";
                hb::ui::show_save_dialog(on_path_picked, &app.extract_save_pick, window, kPdfFilter, 2, def.c_str());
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
            ImGui::OpenPopup("Edit text");
            app.open_text_editor = false;
        }
        if (ImGui::BeginPopupModal("Edit text", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            auto* m = app.find_markup(app.edit_markup_id);
            ImGui::Text("%s", (m && m->kind == hb::pdf::MarkupKind::CommentNote)
                                  ? "Enter comment / note:" : "Enter text to place on page:");
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            ImGui::InputTextMultiline("##txt_in", app.edit_buf, sizeof(app.edit_buf), ImVec2(ImGui::GetFontSize() * 34.0f, ImGui::GetFontSize() * 13.0f));
            const bool ctrl_enter = io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
            if (ImGui::Button("Apply", ImVec2(100, 0)) || ctrl_enter) {
                if (m != nullptr) {
                    if (app.edit_buf[0] == '\0') {
                        if (app.edit_is_new) app.discard_new_markup(m->id);
                        else app.erase_markup(m->id);
                    } else if (m->text != app.edit_buf) {
                        if (!app.edit_is_new) app.push_undo();
                        m->text = app.edit_buf;
                        if (m->kind == hb::pdf::MarkupKind::TextBox) fit_box_to_text(*m);
                        app.unsaved_changes = true;
                    }
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(100, 0)) || (!ctrl_enter && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
                if (m != nullptr && app.edit_is_new) app.discard_new_markup(m->id);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("Ctrl+Enter applies, Esc cancels");
            if (ImGui::GetTime() < app.text_first_until) {
                ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, app.dark_theme), "Apply or cancel this text first.");
            }
            ImGui::EndPopup();
        }
        app.editing_text = app.open_text_editor || ImGui::IsPopupOpen("Edit text");

        // Leaving with unsaved markups
        const ImVec2 middle = ImGui::GetMainViewport()->GetCenter();
        if (std::exchange(app.ask_unsaved, false)) ImGui::OpenPopup("Unsaved markups");
        ImGui::SetNextWindowPos(middle, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("Unsaved markups", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            const bool closing = app.next == PdfAppState::Next::Close;
            ImGui::Text("%s has markups that are not saved.", utf8(app.doc.path().filename()).c_str());
            ImGui::Text("Save them before %s?", closing ? "closing" : "opening another file");
            ImGui::Spacing();
            const bool enter = !ImGui::IsWindowAppearing() &&
                               (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
            ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
            const bool save = ImGui::Button(app.save_in_place ? "Save" : "Save...", ImVec2(110, 0));
            ImGui::PopStyleColor(2);
            if (save || enter) {
                ImGui::CloseCurrentPopup();
                app.save(window, false); // carries on once it is saved
            }
            ImGui::SameLine();
            if (ImGui::Button("Don't save", ImVec2(110, 0))) {
                ImGui::CloseCurrentPopup();
                app.go_on();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(110, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                ImGui::CloseCurrentPopup();
                app.next = PdfAppState::Next::Nothing;
            }
            ImGui::EndPopup();
        }

        // Work left behind by a crash
        if (std::exchange(app.open_leftovers, false)) ImGui::OpenPopup("Unsaved markups found");
        ImGui::SetNextWindowPos(middle, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal("Unsaved markups found", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("The app did not close normally. These markups were not saved:");
            int discard = -1;
            for (int i = 0; i < static_cast<int>(app.leftovers.size()); ++i) {
                const auto& l = app.leftovers[static_cast<std::size_t>(i)];
                ImGui::PushID(i);
                ImGui::Separator();
                const auto when = static_cast<std::time_t>(l.work.written_at);
                char time_text[64] = "";
                if (const std::tm* t = std::localtime(&when)) std::strftime(time_text, sizeof(time_text), "%b %d, %H:%M", t);
                ImGui::TextUnformatted(utf8(l.work.source.filename()).c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", utf8(l.work.source).c_str());
                ImGui::TextDisabled("%zu markup%s, %s", l.work.markups.size(), l.work.markups.size() == 1 ? "" : "s", time_text);
                if (ImGui::Button("Restore", ImVec2(110, 0))) {
                    app.restore_next = i;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button(app.discard_asked == i ? "Really delete?###discard" : "Delete###discard", ImVec2(130, 0))) {
                    if (app.discard_asked == i) discard = i;
                    else app.discard_asked = i;
                }
                ImGui::PopID();
            }
            if (discard >= 0) {
                std::error_code ec;
                std::filesystem::remove(app.leftovers[static_cast<std::size_t>(discard)].file, ec);
                app.leftovers.erase(app.leftovers.begin() + discard);
                app.discard_asked = -1;
            }
            ImGui::Separator();
            if (ImGui::Button("Decide later", ImVec2(130, 0)) || app.leftovers.empty()) {
                app.leftovers.clear();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("Anything you leave is offered again next time.");
            ImGui::EndPopup();
        }

        static constexpr hb::ui::ShortcutEntry kPdfKeys[] = {
            {"Ctrl+O", "Open a file"},
            {"Ctrl+S / Ctrl+Shift+S", "Save / Save as"},
            {"Ctrl+F", "Search"},
            {"Ctrl+Z / Ctrl+Y", "Undo / Redo markups"},
            {"Ctrl+B", "Show or hide the side panel"},
            {"Ctrl+Shift+C", "Copy the current view as a picture"},
            {"Ctrl+V", "Paste copied section snapshot"},
            {"Shift + Resize", "Stretch a pasted section out of proportion"},
            {"Shift + Drag", "Snap Measure / Arrow / Callout to 45 deg"},
            {"Left / Right", "Previous / Next sheet, same position"},
            {"Alt+Left / Alt+Right", "Back / Forward after a jump"},
            {"Up / Down", "Scroll, then turn the page"},
            {"Home / End", "First / Last sheet"},
            {"Mouse wheel", "Scroll or zoom (Wheel button)"},
            {"Shift + wheel", "Move sideways"},
            {"Ctrl + wheel / Ctrl +/-", "Zoom in and out"},
            {"Ctrl+0 / Ctrl+2", "Fit page / Fit width"},
            {"Ctrl+1", "Zoom to 100%"},
            {"Z", "Zoom to an area you drag"},
            {"Middle drag", "Pan with any tool"},
            {"Double-click", "Edit a text box, comment or callout (Pan or Select)"},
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
                        utf8(app.doc.path().filename()).c_str(),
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

        if (app.view_settling || app.pinned_settling || app.searching) idle_frames = std::max(idle_frames, 2); // keep going until the sharp redraw
        ++frame_counter;
        if (!screenshot_path.empty() && frame_counter >= 5) {
            hb::ui::save_renderer_png(renderer, screenshot_path);
            running = false;
        }
        if (screenshot_path.empty()) SDL_RenderPresent(renderer);
    }

    if (screenshot_path.empty()) {
        prefs.load(prefs_path); // other windows may have changed it
        prefs.set_bool("dark_theme", app.dark_theme);
        prefs.set_bool("wheel_scrolls", app.wheel_scrolls);
        prefs.set_bool("show_links", app.show_links);
        hb::ui::save_window(window, prefs);
        prefs.save(prefs_path);
    }

    app.renders.stop();
    app.stop_reading_text();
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
