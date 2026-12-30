#include "hb/convert/converter.hpp"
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
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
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

struct BatchConvertJob {
    std::atomic<bool> running{false};
    std::atomic<bool> cancel{false};
    std::atomic<std::size_t> done_count{0};
    std::atomic<std::size_t> total_count{0};
    std::mutex mutex;
    bool has_results = false;
    std::vector<hb::convert::ConvertItemResult> pending_results;
    std::string done_msg;
    std::thread worker;

    ~BatchConvertJob() {
        cancel.store(true, std::memory_order_relaxed);
        if (worker.joinable()) worker.join();
    }

    void start(std::vector<std::filesystem::path> inputs,
               std::filesystem::path out_dir,
               hb::convert::ConvertOptions base_opts) {
        if (running.load() || inputs.empty()) return;
        if (worker.joinable()) worker.join();
        cancel.store(false, std::memory_order_relaxed);
        done_count.store(0, std::memory_order_relaxed);
        total_count.store(inputs.size(), std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex);
            has_results = false;
            pending_results.clear();
        }
        running.store(true, std::memory_order_release);

        worker = std::thread([this, inputs = std::move(inputs), out_dir = std::move(out_dir), base_opts]() {
            const std::size_t n = inputs.size();
            std::vector<hb::convert::ConvertItemResult> out(n);
            auto batch_opts = base_opts;
            batch_opts.taken = std::make_shared<hb::convert::OutputNames>();
            for (const auto& p : inputs) batch_opts.taken->claim(p);
            std::atomic<std::size_t> next_idx{0};
            const unsigned hw = std::thread::hardware_concurrency();
            const std::size_t threads = std::min<std::size_t>(std::max<unsigned>(1u, std::min<unsigned>(hw == 0 ? 2 : hw, 4)), n);

            std::vector<std::thread> pool;
            pool.reserve(threads);
            for (std::size_t t = 0; t < threads; ++t) {
                pool.emplace_back([&]() {
                    while (!cancel.load(std::memory_order_relaxed)) {
                        const std::size_t i = next_idx.fetch_add(1, std::memory_order_relaxed);
                        if (i >= n) break;
                        auto opts = batch_opts;
                        opts.seq_index = base_opts.seq_start + static_cast<int>(i);
                        out[i] = hb::convert::convert_image(inputs[i], out_dir, opts);
                        done_count.fetch_add(1, std::memory_order_relaxed);
                    }
                });
            }
            for (auto& th : pool) th.join();

            std::uint64_t saved = 0;
            int ok_cnt = 0;
            int skip_cnt = 0;
            std::vector<hb::convert::ConvertItemResult> compact;
            for (auto& r : out) {
                if (r.src.empty()) continue;
                if (r.skipped) {
                    ++skip_cnt;
                } else if (r.ok) {
                    ++ok_cnt;
                    if (r.bytes_before > r.bytes_after) saved += (r.bytes_before - r.bytes_after);
                }
                compact.push_back(std::move(r));
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                pending_results = std::move(compact);
                if (base_opts.rename_only) {
                    done_msg = (cancel.load() ? "Cancelled - renamed " : "Renamed ") +
                               std::to_string(ok_cnt) + "/" + std::to_string(n) + " files" +
                               (skip_cnt > 0 ? (" (" + std::to_string(skip_cnt) + " skipped).") : " (no re-encode).");
                } else {
                    done_msg = (cancel.load() ? "Cancelled - converted " : "Converted ") +
                               std::to_string(ok_cnt) + "/" + std::to_string(n) +
                               " images - saved " + hb::format_bytes(saved) +
                               (skip_cnt > 0 ? (", " + std::to_string(skip_cnt) + " skipped.") : " (EXIF/GPS stripped).");
                }
                has_results = true;
            }
            running.store(false, std::memory_order_release);
        });
    }
};

// Making a PDF of many photos takes a while, so the window must not wait for it.
struct PdfJob {
    std::atomic<bool> running{false};
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    std::string message;
    std::thread worker;

    ~PdfJob() {
        cancel.store(true);
        if (worker.joinable()) worker.join();
    }

    void start(std::vector<std::filesystem::path> images, hb::convert::ConvertOptions opts, std::filesystem::path to) {
        if (running.load()) return;
        if (worker.joinable()) worker.join();
        cancel.store(false);
        running.store(true);
        worker = std::thread([this, images = std::move(images), opts = std::move(opts), to = std::move(to)] {
            std::string err;
            std::vector<std::filesystem::path> left_out;
            if (!hb::convert::combine_images_to_pdf(images, opts, to, &err, &left_out, &cancel)) {
                message = "PDF export failed: " + err;
            } else {
                message = "Exported photo submittal PDF: " + hb::path_utf8(to);
                if (!left_out.empty()) {
                    message = "PDF made, but " + std::to_string(left_out.size()) + " of " + std::to_string(images.size()) +
                              " pictures could not be read and are missing, such as " + hb::path_utf8(left_out.front().filename()) + ".";
                }
            }
            done.store(true);
            running.store(false);
        });
    }
};

} // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && std::string_view(argv[i]) == "--version") {
            std::printf("%s\n", hb::kVersion);
            return 0;
        }
    }

    const bool portable = hb::is_portable_mode(argc, argv);
    const auto prefs_path = hb::resolve_config_dir("Convert", portable) / "prefs.ini";
    hb::Prefs prefs;
    prefs.load(prefs_path);
    bool dark = prefs.get_bool("dark_theme", true);
    const int init_w = std::clamp(prefs.get_int("win_w", 1060), 820, 2560);
    const int init_h = std::clamp(prefs.get_int("win_h", 660), 540, 1600);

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
    PendingPick files_pick{.wake_event = wake_evt};
    PendingPick folder_pick{.wake_event = wake_evt};
    PendingPick out_pick{.wake_event = wake_evt};
    PendingPick pdf_pick{.wake_event = wake_evt};

    std::string title = std::string("HazardBytes Convert v") + hb::kVersion + (portable ? " [Portable]" : "");
    SDL_Window* window = SDL_CreateWindow(title.c_str(), init_w, init_h, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (window) SDL_SetWindowMinimumSize(window, 820, 540);
    if (screenshot_path.empty()) hb::ui::restore_window(window, prefs);
    SDL_Renderer* renderer = window ? SDL_CreateRenderer(window, screenshot_path.empty() ? nullptr : "software") : nullptr;
    if (!renderer && window) renderer = SDL_CreateRenderer(window, nullptr);
    if (!renderer) { SDL_Quit(); return 1; }
    if (screenshot_path.empty()) SDL_SetRenderVSync(renderer, 1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ImGui::GetIO().IniFilename = nullptr;
    hb::ui::load_system_fonts(15.0f);
    hb::ui::apply_theme(dark, hb::ui::kAccentConvert);
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);

    std::vector<std::filesystem::path> queue;
    std::vector<hb::convert::ConvertItemResult> results;
    std::filesystem::path out_dir;
    std::filesystem::path base_input_root;
    hb::convert::ConvertOptions opts{};
    int max_dim_idx = std::clamp(prefs.get_int("max_dim_idx", 2), 0, 4);
    int target_sz_idx = std::clamp(prefs.get_int("target_sz_idx", 0), 0, 4);
    int name_tmpl_idx = std::clamp(prefs.get_int("name_tmpl_idx", 0), 0, 3);
    int preset_idx = std::clamp(prefs.get_int("preset_idx", 0), 0, 3);
    int resize_mode_idx = std::clamp(prefs.get_int("resize_mode", 0), 0, 3);
    opts.scale_percent = std::clamp(prefs.get_int("scale_percent", 100), 10, 400);
    opts.no_upscale = prefs.get_bool("no_upscale", true);
    int conflict_idx = std::clamp(prefs.get_int("conflict_action", 0), 0, 2);
    opts.preserve_subfolders = prefs.get_bool("preserve_subfolders", true);
    opts.add_field_stamp = prefs.get_bool("field_stamp", false);
    opts.auto_orient = prefs.get_bool("auto_orient", true);
    char find_buf[64]{};
    char repl_buf[64]{};
    static constexpr const char* kPresetLabels[] = {
        "Custom",
        "Field Photo (1920 <=500KB Stamp)",
        "Web / Email (1280px JPG)",
        "Lossless EXIF Strip (PNG)",
    };
    static constexpr int kMaxDims[] = {0, 2560, 1920, 1280, 800};
    static constexpr const char* kMaxDimLabels[] = {"Original", "2560 px", "1920 px", "1280 px", "800 px"};
    static constexpr const char* kResizeModeLabels[] = {"Longest Edge", "Percentage", "Fit Box", "Exact Stretch"};
    static constexpr const char* kRotateLabels[] = {"None", "90 CW", "90 CCW", "180"};
    static constexpr const char* kConflictLabels[] = {"Overwrite", "Auto-Rename (1)", "Skip"};
    static constexpr std::uint64_t kTargetSizes[] = {0, 500ULL * 1024ULL, 1024ULL * 1024ULL, 2ULL * 1024ULL * 1024ULL, 5ULL * 1024ULL * 1024ULL};
    static constexpr const char* kTargetLabels[] = {"Off", "<= 500 KB", "<= 1 MB", "<= 2 MB", "<= 5 MB"};
    static constexpr const char* kTmplLabels[] = {"{name}_hb", "{name}_{w}x{h}", "{name}_{seq}", "{date}_{name}_{seq}"};
    static constexpr const char* kFmtLabels[] = {"JPG (EXIF stripped)", "PNG (EXIF stripped)", "BMP"};
    std::string toast = "Drop JPG / PNG / BMP files or folders here - EXIF auto-oriented & GPS/EXIF stripped.";

    BatchConvertJob batch_job;
    PdfJob pdf_job;
    int selected_row = -1;
    int selected_queue_row = -1;
    std::uint64_t est_before = 0, est_after = 0;
    int est_w = 0, est_h = 0;
    bool preview_show_after = true;
    SDL_Texture* preview_tex = nullptr;
    SDL_Texture* preview_orig_tex = nullptr;
    int preview_w = 0, preview_h = 0;
    int orig_prev_w = 0, orig_prev_h = 0;
    bool open_shortcuts = false;

    auto clear_previews = [&]() {
        if (preview_tex) { SDL_DestroyTexture(preview_tex); preview_tex = nullptr; }
        if (preview_orig_tex) { SDL_DestroyTexture(preview_orig_tex); preview_orig_tex = nullptr; }
        preview_w = preview_h = orig_prev_w = orig_prev_h = 0;
        est_before = est_after = 0;
        est_w = est_h = 0;
    };

    auto load_preview = [&](const std::filesystem::path& p) {
        clear_previews();
        std::vector<std::uint8_t> rgba;
        if (hb::convert::load_image_rgba_thumb(p, 260, preview_w, preview_h, rgba)) {
            preview_tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, preview_w, preview_h);
            if (preview_tex) SDL_UpdateTexture(preview_tex, nullptr, rgba.data(), preview_w * 4);
        }
        preview_show_after = true;
    };

    auto sync_opts = [&]() {
        opts.max_dimension = kMaxDims[max_dim_idx];
        opts.target_max_bytes = kTargetSizes[target_sz_idx];
        opts.name_template = kTmplLabels[name_tmpl_idx];
        opts.resize_mode = static_cast<hb::convert::ResizeMode>(resize_mode_idx);
        opts.conflict_action = static_cast<hb::convert::ConflictAction>(conflict_idx);
        opts.rename_find = find_buf;
        opts.rename_replace = repl_buf;
        opts.base_input_root = base_input_root;
    };

    auto load_estimate_preview = [&](const std::filesystem::path& p) {
        clear_previews();
        sync_opts();
        std::vector<std::uint8_t> orig_rgba, est_rgba;
        if (hb::convert::load_image_rgba_thumb(p, 260, orig_prev_w, orig_prev_h, orig_rgba)) {
            preview_orig_tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, orig_prev_w, orig_prev_h);
            if (preview_orig_tex) SDL_UpdateTexture(preview_orig_tex, nullptr, orig_rgba.data(), orig_prev_w * 4);
        }
        if (hb::convert::estimate_converted_image(p, opts, 260, est_before, est_after, est_w, est_h, preview_w, preview_h, est_rgba)) {
            preview_tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, preview_w, preview_h);
            if (preview_tex) SDL_UpdateTexture(preview_tex, nullptr, est_rgba.data(), preview_w * 4);
        }
        preview_show_after = true;
    };

    if (demo_verify) {
        results.push_back({fs_path_from_utf8("site_photo_001.jpg"), fs_path_from_utf8("site_photo_001_hb.jpg"), 3024, 4032, 1440, 1920, 4820000, 412000, 6, 82, true, false, ""});
        results.push_back({fs_path_from_utf8("footing_rebar_02.png"), fs_path_from_utf8("footing_rebar_02_hb.jpg"), 3840, 2160, 1920, 1080, 6190000, 368000, 1, 85, true, false, ""});
        results.push_back({fs_path_from_utf8("panel_label_03.jpg"), fs_path_from_utf8("panel_label_03_hb.jpg"), 2560, 1920, 1920, 1440, 2140000, 285000, 1, 85, true, false, ""});
        results.push_back({fs_path_from_utf8("ahu01_nameplate.jpg"), fs_path_from_utf8("ahu01_nameplate_hb.jpg"), 2560, 1920, 1920, 1440, 1980000, 0, 1, 0, true, true, ""});
        target_sz_idx = 1;
        opts.add_field_stamp = true;
        toast = "Converted 3/4 images (1 skipped) - EXIF orientation fixed & GPS/EXIF stripped.";
    }

    bool running = true, needs_redraw = true;
    int idle_frames = screenshot_path.empty() ? 2 : 6, frame_counter = 0;

    while (running) {
        const bool job_busy = batch_job.running.load(std::memory_order_acquire);
        const bool pdf_busy = pdf_job.running.load();
        SDL_Event ev;
        const bool got_ev = !screenshot_path.empty()
                                ? SDL_PollEvent(&ev)
                                : ((job_busy || pdf_busy || idle_frames > 0)
                                       ? SDL_WaitEventTimeout(&ev, 16)
                                       : SDL_WaitEvent(&ev));
        if (got_ev) {
            do {
                ImGui_ImplSDL3_ProcessEvent(&ev);
                if (ev.type == SDL_EVENT_QUIT ||
                    (ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && ev.window.windowID == SDL_GetWindowID(window))) {
                    running = false;
                } else if (ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    hb::ui::handle_dpi_scale_change(window, 15.0f);
                } else if (ev.type == SDL_EVENT_DROP_FILE && ev.drop.data) {
                    const auto dp = fs_path_from_utf8(ev.drop.data);
                    std::error_code ec;
                    if (std::filesystem::is_directory(dp, ec) && base_input_root.empty()) base_input_root = dp;
                    const auto expanded = hb::convert::expand_image_paths({dp});
                    queue.insert(queue.end(), expanded.begin(), expanded.end());
                }
                needs_redraw = true;
                idle_frames = 3;
            } while (SDL_PollEvent(&ev));
        }
        if (!screenshot_path.empty()) needs_redraw = true;

        {
            std::lock_guard<std::mutex> lock(files_pick.mutex);
            if (files_pick.has_value) {
                std::vector<std::filesystem::path> raw;
                for (const auto& s : files_pick.paths) raw.push_back(fs_path_from_utf8(s));
                const auto exp = hb::convert::expand_image_paths(raw);
                queue.insert(queue.end(), exp.begin(), exp.end());
                files_pick.has_value = false;
                needs_redraw = true;
            }
        }
        {
            std::lock_guard<std::mutex> lock(folder_pick.mutex);
            if (folder_pick.has_value) {
                std::vector<std::filesystem::path> raw;
                for (const auto& s : folder_pick.paths) raw.push_back(fs_path_from_utf8(s));
                if (!raw.empty() && base_input_root.empty()) base_input_root = raw.front();
                const auto exp = hb::convert::expand_image_paths(raw);
                queue.insert(queue.end(), exp.begin(), exp.end());
                folder_pick.has_value = false;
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
        {
            std::lock_guard<std::mutex> lock(pdf_pick.mutex);
            if (pdf_pick.has_value) {
                const auto pdf_dst = fs_path_from_utf8(pdf_pick.paths.front());
                pdf_pick.has_value = false;
                sync_opts();
                pdf_job.start(queue, opts, pdf_dst);
                toast = "Making the PDF...";
                needs_redraw = true;
            }
        }
        if (pdf_job.done.exchange(false)) {
            toast = pdf_job.message;
            needs_redraw = true;
            idle_frames = 3;
        }
        {
            std::lock_guard<std::mutex> lock(batch_job.mutex);
            if (batch_job.has_results) {
                results = std::move(batch_job.pending_results);
                toast = std::move(batch_job.done_msg);
                batch_job.has_results = false;
                selected_row = -1;
                needs_redraw = true;
            }
        }

        if (job_busy) needs_redraw = true;
        if (!needs_redraw && idle_frames <= 0) continue;
        needs_redraw = false;
        if (idle_frames > 0) --idle_frames;

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        if (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_F1)) open_shortcuts = true;

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin("ConvertRoot", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        {
            const std::string sub = std::string("v") + hb::kVersion + "  -  Offline Batch Image Compressor & EXIF/GPS Stripper";
            hb::ui::draw_brand_header("Convert", sub.c_str(), hb::ui::kAccentConvert, portable, dark);
        }

        ImGui::BeginDisabled(job_busy);
        if (ImGui::Button("Add Images...")) {
            static constexpr SDL_DialogFileFilter kImg[] = {{"Images", "jpg;jpeg;png;bmp"}, {"All files", "*"}};
            SDL_ShowOpenFileDialog(on_picked, &files_pick, window, kImg, 2, nullptr, true);
        }
        hb::ui::same_line_wrap(106.0f, 6.0f);
        if (ImGui::Button("Add Folder...")) {
            SDL_ShowOpenFolderDialog(on_picked, &folder_pick, window, nullptr, false);
        }
        hb::ui::same_line_wrap(120.0f, 6.0f);
        if (ImGui::Button("Output Folder...")) {
            SDL_ShowOpenFolderDialog(on_picked, &out_pick, window, nullptr, false);
        }
        hb::ui::same_line_wrap(60.0f, 6.0f);
        if (ImGui::Button("Clear")) {
            queue.clear();
            results.clear();
            base_input_root.clear();
            selected_row = -1;
            selected_queue_row = -1;
            clear_previews();
        }
        hb::ui::same_line_wrap(106.0f, 6.0f);
        ImGui::BeginDisabled(queue.empty());
        if (ImGui::Button(pdf_busy ? "Making PDF...###pdf" : "Export PDF...###pdf") && !pdf_busy) {
            static constexpr SDL_DialogFileFilter kPdf[] = {{"PDF document", "pdf"}, {"All files", "*"}};
            hb::ui::show_save_dialog(on_picked, &pdf_pick, window, kPdf, 2, "field_photos.pdf");
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        hb::ui::same_line_wrap(110.0f, 6.0f);
        if (job_busy) {
            if (ImGui::Button("Cancel")) batch_job.cancel.store(true);
            hb::ui::same_line_wrap(200.0f, 8.0f);
            const std::size_t dn = batch_job.done_count.load();
            const std::size_t tot = batch_job.total_count.load();
            ImGui::ProgressBar(tot > 0 ? static_cast<float>(dn) / static_cast<float>(tot) : 0.0f,
                               ImVec2(180.0f, 0.0f), (std::to_string(dn) + "/" + std::to_string(tot)).c_str());
        } else {
            ImGui::BeginDisabled(queue.empty());
            ImGui::PushStyleColor(ImGuiCol_Button, hb::ui::kHazardAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
            if (ImGui::Button(opts.rename_only ? "Rename All" : "Convert All")) {
                sync_opts();
                batch_job.start(queue, out_dir, opts);
            }
            ImGui::PopStyleColor(2);
            ImGui::EndDisabled();
        }

        if (ImGui::BeginTabBar("ConvertOptTabs")) {
            if (ImGui::BeginTabItem("Resize & Format")) {
                ImGui::SetNextItemWidth(205.0f);
                if (ImGui::Combo("Preset", &preset_idx, kPresetLabels, 4)) {
                    if (preset_idx == 1) {
                        opts.format = hb::convert::OutputFormat::Jpg;
                        resize_mode_idx = 0; max_dim_idx = 2; target_sz_idx = 1; opts.add_field_stamp = true; opts.auto_orient = true;
                    } else if (preset_idx == 2) {
                        opts.format = hb::convert::OutputFormat::Jpg;
                        resize_mode_idx = 0; max_dim_idx = 3; target_sz_idx = 0; opts.jpg_quality = 80; opts.add_field_stamp = false; opts.auto_orient = true;
                    } else if (preset_idx == 3) {
                        opts.format = hb::convert::OutputFormat::Png;
                        resize_mode_idx = 0; max_dim_idx = 0; target_sz_idx = 0; opts.add_field_stamp = false; opts.auto_orient = true;
                    }
                    if (selected_queue_row >= 0 && selected_queue_row < static_cast<int>(queue.size())) {
                        load_estimate_preview(queue[static_cast<std::size_t>(selected_queue_row)]);
                    }
                }
                hb::ui::same_line_wrap(215.0f, 8.0f);
                int fmt_i = static_cast<int>(opts.format);
                ImGui::SetNextItemWidth(160.0f);
                if (ImGui::Combo("Format", &fmt_i, kFmtLabels, 3)) opts.format = static_cast<hb::convert::OutputFormat>(fmt_i);
                hb::ui::same_line_wrap(175.0f, 8.0f);
                ImGui::SetNextItemWidth(118.0f);
                ImGui::Combo("Resize", &resize_mode_idx, kResizeModeLabels, 4);
                if (resize_mode_idx == 0) {
                    hb::ui::same_line_wrap(165.0f, 8.0f);
                    ImGui::SetNextItemWidth(98.0f);
                    ImGui::Combo("Max Size", &max_dim_idx, kMaxDimLabels, 5);
                } else if (resize_mode_idx == 1) {
                    hb::ui::same_line_wrap(120.0f, 8.0f);
                    ImGui::SetNextItemWidth(76.0f);
                    ImGui::InputInt("%", &opts.scale_percent, 10, 25);
                    opts.scale_percent = std::clamp(opts.scale_percent, 10, 400);
                } else {
                    hb::ui::same_line_wrap(180.0f, 8.0f);
                    ImGui::SetNextItemWidth(68.0f);
                    ImGui::InputInt("W", &opts.box_width, 0, 0);
                    ImGui::SameLine(0.0f, 4.0f);
                    ImGui::SetNextItemWidth(68.0f);
                    ImGui::InputInt("H", &opts.box_height, 0, 0);
                    opts.box_width = std::clamp(opts.box_width, 16, 16000);
                    opts.box_height = std::clamp(opts.box_height, 16, 16000);
                }
                if (opts.format == hb::convert::OutputFormat::Jpg) {
                    hb::ui::same_line_wrap(165.0f, 8.0f);
                    ImGui::SetNextItemWidth(104.0f);
                    ImGui::Combo("Target", &target_sz_idx, kTargetLabels, 5);
                    if (target_sz_idx == 0) {
                        hb::ui::same_line_wrap(150.0f, 8.0f);
                        ImGui::SetNextItemWidth(92.0f);
                        ImGui::SliderInt("Quality", &opts.jpg_quality, 30, 100);
                    }
                }
                ImGui::Checkbox("No Upscale", &opts.no_upscale);
                ImGui::SameLine(0.0f, 12.0f);
                ImGui::Checkbox("Auto-Orient", &opts.auto_orient);
                ImGui::SameLine(0.0f, 12.0f);
                ImGui::Checkbox("Field Stamp", &opts.add_field_stamp);
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Batch Rename")) {
                ImGui::SetNextItemWidth(165.0f);
                ImGui::Combo("Template", &name_tmpl_idx, kTmplLabels, 4);
                hb::ui::same_line_wrap(160.0f, 8.0f);
                ImGui::SetNextItemWidth(115.0f);
                ImGui::InputText("Find", find_buf, sizeof(find_buf));
                hb::ui::same_line_wrap(175.0f, 8.0f);
                ImGui::SetNextItemWidth(115.0f);
                ImGui::InputText("Replace", repl_buf, sizeof(repl_buf));
                hb::ui::same_line_wrap(140.0f, 8.0f);
                ImGui::SetNextItemWidth(76.0f);
                ImGui::InputInt("Start #", &opts.seq_start, 1, 10);
                if (opts.seq_start < 0) opts.seq_start = 0;
                ImGui::Checkbox("Rename Only (copy without re-encoding pixels)", &opts.rename_only);
                ImGui::SameLine(0.0f, 16.0f);
                ImGui::TextDisabled("Tokens: {name}  {w}  {h}  {seq}  {date}");
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Adjust & Output")) {
                int rot_i = static_cast<int>(opts.rotate);
                ImGui::SetNextItemWidth(96.0f);
                if (ImGui::Combo("Rotate", &rot_i, kRotateLabels, 4)) opts.rotate = static_cast<hb::convert::RotateMode>(rot_i);
                hb::ui::same_line_wrap(70.0f, 10.0f);
                ImGui::Checkbox("Flip H", &opts.flip_h);
                hb::ui::same_line_wrap(70.0f, 8.0f);
                ImGui::Checkbox("Flip V", &opts.flip_v);
                hb::ui::same_line_wrap(88.0f, 8.0f);
                ImGui::Checkbox("Grayscale", &opts.grayscale);
                hb::ui::same_line_wrap(155.0f, 10.0f);
                ImGui::SetNextItemWidth(95.0f);
                ImGui::SliderInt("Bright", &opts.brightness, -50, 50);
                hb::ui::same_line_wrap(165.0f, 10.0f);
                ImGui::SetNextItemWidth(95.0f);
                ImGui::SliderInt("Contrast", &opts.contrast, -50, 50);

                ImGui::SetNextItemWidth(145.0f);
                ImGui::Combo("If exists", &conflict_idx, kConflictLabels, 3);
                ImGui::SameLine(0.0f, 12.0f);
                ImGui::Checkbox("Keep Subfolders", &opts.preserve_subfolders);
                ImGui::SameLine(0.0f, 12.0f);
                ImGui::Checkbox("Keep Date", &opts.preserve_timestamps);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }

        if (!out_dir.empty()) ImGui::TextDisabled("Output: %s%s", hb::path_utf8(out_dir).c_str(), opts.preserve_subfolders ? " (mirrors subfolders)" : "");
        else ImGui::TextDisabled("Output: Next to source (%s%s)", kTmplLabels[name_tmpl_idx],
                                 opts.rename_only ? ".<orig>" : hb::convert::output_format_ext(opts.format));

        const float pane_h = std::max(120.0f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 6.0f);
        const bool show_preview = ((preview_tex != nullptr || preview_orig_tex != nullptr) &&
                                   ((selected_row >= 0 && selected_row < static_cast<int>(results.size())) ||
                                    (selected_queue_row >= 0 && selected_queue_row < static_cast<int>(queue.size()))));
        const float tbl_w = show_preview ? (ImGui::GetContentRegionAvail().x - 270.0f) : 0.0f;
        ImGui::BeginChild("ConvTablePane", ImVec2(tbl_w, pane_h), true);
        if (results.empty() && queue.empty()) {
            ImGui::TextDisabled("Click 'Add Images...', 'Add Folder...', or drag & drop photos/folders onto this window.");
        } else if (!results.empty()) {
            if (ImGui::BeginTable("ResTable", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch, 2.2f);
                ImGui::TableSetupColumn("Dimensions", ImGuiTableColumnFlags_WidthFixed, 165.0f);
                ImGui::TableSetupColumn("Before", ImGuiTableColumnFlags_WidthFixed, 85.0f);
                ImGui::TableSetupColumn("After", ImGuiTableColumnFlags_WidthFixed, 85.0f);
                ImGui::TableSetupColumn("Saved / Status", ImGuiTableColumnFlags_WidthFixed, 130.0f);
                ImGui::TableHeadersRow();
                for (int ri = 0; ri < static_cast<int>(results.size()); ++ri) {
                    const auto& r = results[ri];
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::PushID(ri);
                    if (ImGui::Selectable(hb::path_utf8(r.src.filename()).c_str(), ri == selected_row, ImGuiSelectableFlags_SpanAllColumns)) {
                        selected_row = ri;
                        load_preview(std::filesystem::exists(r.dst) ? r.dst : r.src);
                    }
                    ImGui::PopID();
                    ImGui::TableSetColumnIndex(1);
                    if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
                    ImGui::Text("%dx%d -> %dx%d", r.orig_w, r.orig_h, r.out_w, r.out_h);
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextUnformatted(hb::format_bytes(r.bytes_before).c_str());
                    ImGui::TableSetColumnIndex(3);
                    ImGui::TextUnformatted(hb::format_bytes(r.bytes_after).c_str());
                    if (hb::ui::fonts().mono) ImGui::PopFont();
                    ImGui::TableSetColumnIndex(4);
                    if (r.skipped) {
                        ImGui::TextColored(hb::ui::warn_fg(dark), "Skipped (exists)");
                    } else if (r.ok && opts.rename_only) {
                        ImGui::TextColored(hb::ui::ok_fg(dark), "Renamed");
                    } else if (r.ok && r.over_target) {
                        ImGui::TextColored(hb::ui::warn_fg(dark), "Over the size limit");
                    } else if (r.ok && r.bytes_after > r.bytes_before && r.bytes_before > 0) {
                        ImGui::Text("%.0f%% larger", 100.0 * (static_cast<double>(r.bytes_after) / static_cast<double>(r.bytes_before) - 1.0));
                    } else if (r.ok && r.bytes_before > 0) {
                        const double pct = 100.0 * (1.0 - static_cast<double>(r.bytes_after) / static_cast<double>(r.bytes_before));
                        ImGui::TextColored(hb::ui::ok_fg(dark), "%.0f%% smaller", pct);
                    } else if (r.ok) {
                        ImGui::TextColored(hb::ui::ok_fg(dark), "OK");
                    } else {
                        ImGui::TextColored(hb::ui::err_fg(dark), "%s", r.error.c_str());
                    }
                }
                ImGui::EndTable();
            }
        } else {
            sync_opts();
            ImGui::Text("Queued: %zu image(s) (click a row for Before/After preview)", queue.size());
            if (ImGui::BeginTable("QueueTable", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchSame)) {
                ImGui::TableSetupColumn("Original Name");
                ImGui::TableSetupColumn("New Name (Preview)");
                ImGui::TableHeadersRow();
                for (int qi = 0; qi < static_cast<int>(queue.size()); ++qi) {
                    const std::string ext = opts.rename_only ? hb::path_utf8(queue[qi].extension()) : hb::convert::output_format_ext(opts.format);
                    const std::string new_name = hb::convert::format_output_stem_ex(opts, hb::path_utf8(queue[qi].stem()), 0, 0, opts.seq_start + qi) + ext;
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::PushID(3000 + qi);
                    if (ImGui::Selectable(hb::path_utf8(queue[qi].filename()).c_str(), qi == selected_queue_row, ImGuiSelectableFlags_SpanAllColumns)) {
                        selected_queue_row = qi;
                        selected_row = -1;
                        load_estimate_preview(queue[qi]);
                    }
                    ImGui::PopID();
                    ImGui::TableSetColumnIndex(1);
                    if (hb::ui::fonts().mono) ImGui::PushFont(hb::ui::fonts().mono);
                    ImGui::TextColored(hb::ui::accent_fg(hb::ui::kHazardAmber, dark), "%s", new_name.c_str());
                    if (hb::ui::fonts().mono) ImGui::PopFont();
                }
                ImGui::EndTable();
            }
        }
        ImGui::EndChild();

        if (show_preview) {
            ImGui::SameLine();
            ImGui::BeginChild("ConvPreview", ImVec2(0, pane_h), true);
            if (preview_orig_tex != nullptr && preview_tex != nullptr) {
                if (hb::ui::compact_button(preview_show_after ? "Show Original" : "Show Estimate")) {
                    preview_show_after = !preview_show_after;
                }
                ImGui::SameLine();
                ImGui::TextDisabled(preview_show_after ? "After" : "Before");
            } else {
                ImGui::TextDisabled("Preview");
            }
            if (est_before > 0 && est_after > 0) {
                const double pct = 100.0 * (1.0 - static_cast<double>(est_after) / static_cast<double>(est_before));
                ImGui::TextDisabled("%s -> ~%s (%.0f%%)", hb::format_bytes(est_before).c_str(),
                                    hb::format_bytes(est_after).c_str(), pct);
                ImGui::TextDisabled("Output: %dx%d", est_w, est_h);
            }
            ImGui::Separator();
            SDL_Texture* show_tx = (!preview_show_after && preview_orig_tex) ? preview_orig_tex : preview_tex;
            const int sw = (!preview_show_after && preview_orig_tex) ? orig_prev_w : preview_w;
            const int sh = (!preview_show_after && preview_orig_tex) ? orig_prev_h : preview_h;
            if (show_tx && sw > 0) {
                const float avail_w = ImGui::GetContentRegionAvail().x;
                const float sc = std::min(1.0f, avail_w / static_cast<float>(sw));
                ImGui::Image(reinterpret_cast<ImTextureID>(show_tx),
                             ImVec2(sw * sc, sh * sc));
            }
            ImGui::EndChild();
        }

        static constexpr hb::ui::ShortcutEntry kConvKeys[] = {
            {"F1", "Show keyboard shortcuts"},
            {"Esc", "Close active modal"},
        };
        hb::ui::draw_shortcuts_modal(open_shortcuts, "HazardBytes Convert", kConvKeys, std::size(kConvKeys));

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

    clear_previews();
    if (screenshot_path.empty()) {
        prefs.set_bool("dark_theme", dark);
        prefs.set_int("preset_idx", preset_idx);
        prefs.set_int("resize_mode", resize_mode_idx);
        prefs.set_int("scale_percent", opts.scale_percent);
        prefs.set_bool("no_upscale", opts.no_upscale);
        prefs.set_int("conflict_action", conflict_idx);
        prefs.set_bool("preserve_subfolders", opts.preserve_subfolders);
        prefs.set_int("max_dim_idx", max_dim_idx);
        prefs.set_int("target_sz_idx", target_sz_idx);
        prefs.set_int("name_tmpl_idx", name_tmpl_idx);
        prefs.set_bool("field_stamp", opts.add_field_stamp);
        prefs.set_bool("auto_orient", opts.auto_orient);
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
