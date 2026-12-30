#include "hb/disk/cleanup.hpp"
#include "hb/files.hpp"
#include "hb/disk/analysis.hpp"
#include "hb/fs_links.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <string_view>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shellapi.h>
#endif

namespace hb::disk {
namespace {

bool starts_with_icase(std::string_view s, std::string_view prefix) {
    if (prefix.empty()) {
        return true;
    }
    if (s.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

// Changed within the last `hours`, or impossible to tell.
bool too_new(const std::filesystem::path& p, int hours) {
    if (hours <= 0) return false;
#ifdef _WIN32
    // Installers give the files they unpack their original, old "modified" date, so the day the file
    // appeared on this computer counts as well.
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &info)) return true;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto ticks = [](const FILETIME& t) {
        return static_cast<long long>((static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime);
    };
    const long long newest = std::max(ticks(info.ftCreationTime), ticks(info.ftLastWriteTime));
    return ticks(now) - newest < hours * 36000000000LL; // 100 ns units
#else
    std::error_code ec;
    const auto changed = std::filesystem::last_write_time(p, ec);
    return ec || std::filesystem::file_time_type::clock::now() - changed < std::chrono::hours(hours);
#endif
}

bool dir_exists(const std::filesystem::path& p) {
    if (p.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(p, ec) && !ec;
}

void measure_dir(const std::filesystem::path& root,
                 std::string_view prefix,
                 std::uint64_t& bytes_out,
                 std::uint64_t& files_out,
                 std::atomic<bool>* cancel_flag,
                 int min_age_hours = 0) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) {
        return;
    }
    std::filesystem::recursive_directory_iterator it(
        root,
        std::filesystem::directory_options::skip_permission_denied,
        ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            return;
        }
        std::error_code st_ec;
        const auto st = it->symlink_status(st_ec);
        if (st_ec || hb::is_link(it->path())) {
            it.disable_recursion_pending();
            continue;
        }
        if (std::filesystem::is_regular_file(st)) {
            if (!prefix.empty()) {
                const std::string fname = hb::path_utf8(it->path().filename());
                if (!starts_with_icase(fname, prefix)) {
                    continue;
                }
            }
            if (too_new(it->path(), min_age_hours)) continue;
            const auto sz = it->file_size(st_ec);
            if (!st_ec) {
                bytes_out += sz;
                files_out += 1;
            }
        }
    }
}

void clean_dir(const std::filesystem::path& root,
               std::string_view prefix,
               CleanupReport& report,
               std::atomic<bool>* cancel_flag,
               int min_age_hours = 0) {
    if (root.empty() || is_protected_system_path(hb::path_utf8(root))) {
        return;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) {
        return;
    }

    std::vector<std::filesystem::path> files;
    std::vector<std::filesystem::path> dirs;

    std::filesystem::recursive_directory_iterator it(
        root,
        std::filesystem::directory_options::skip_permission_denied,
        ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            return;
        }
        std::error_code st_ec;
        const auto st = it->symlink_status(st_ec);
        if (st_ec || hb::is_link(it->path())) {
            it.disable_recursion_pending();
            continue;
        }
        if (std::filesystem::is_directory(st)) {
            if (prefix.empty() && !too_new(it->path(), min_age_hours)) {
                dirs.push_back(it->path());
            }
        } else if (std::filesystem::is_regular_file(st)) {
            if (!prefix.empty()) {
                const std::string fname = hb::path_utf8(it->path().filename());
                if (!starts_with_icase(fname, prefix)) {
                    continue;
                }
            }
            if (!too_new(it->path(), min_age_hours)) files.push_back(it->path());
        }
    }

    for (const auto& f : files) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            return;
        }
        std::error_code rm_ec;
        const auto sz = std::filesystem::file_size(f, rm_ec);
        const std::uint64_t fsize = rm_ec ? 0 : sz;
        rm_ec.clear();
        if (std::filesystem::remove(f, rm_ec) && !rm_ec) {
            report.bytes_freed += fsize;
            report.files_removed += 1;
        } else {
            report.files_skipped += 1;
        }
    }

    // Remove empty subdirectories deepest-first (never removes root itself).
    std::sort(dirs.begin(), dirs.end(), [](const auto& a, const auto& b) {
        return a.native().size() > b.native().size();
    });
    for (const auto& d : dirs) {
        std::error_code rm_ec;
        if (std::filesystem::is_empty(d, rm_ec) && !rm_ec) {
            std::filesystem::remove(d, rm_ec);
        }
    }
}

} // namespace

bool looks_like_temp_folder(const std::filesystem::path& p) {
    for (const auto& part : p) {
        const std::string name = hb::path_utf8(part);
        if (name.size() <= 5 && (starts_with_icase(name, "temp") || starts_with_icase(name, "tmp"))) return true;
    }
    return false;
}

const char* cleanup_category_name(CleanupCategory cat) {
    switch (cat) {
        case CleanupCategory::WindowsTemp: return "System Temp";
        case CleanupCategory::CrashDumps: return "Crash Dumps";
        case CleanupCategory::ThumbnailCache: return "Thumbnails";
        case CleanupCategory::ShaderCache: return "GPU Shaders";
        case CleanupCategory::BrowserCache: return "Browser Cache";
        case CleanupCategory::DevCache: return "Dev Cache";
        case CleanupCategory::RecycleBin: return "Recycle Bin";
    }
    return "Cache";
}

std::vector<CleanupTarget> discover_cleanup_targets() {
    std::vector<CleanupTarget> targets;
#ifdef _WIN32
    const auto temp_dir = hb::env_path("TEMP");
    const auto local_app = hb::env_path("LOCALAPPDATA");
    const auto user_profile = hb::env_path("USERPROFILE");

    if (dir_exists(temp_dir) && looks_like_temp_folder(temp_dir)) {
        CleanupTarget t{};
        t.id = "win_temp";
        t.name = "Windows User Temp";
        t.description = "Temporary files older than a day (%TEMP%). Newer and in-use files are left alone.";
        t.min_age_hours = 24;
        t.category = CleanupCategory::WindowsTemp;
        t.paths.push_back(temp_dir);
        t.default_selected = true;
        targets.push_back(std::move(t));
    }

    if (!local_app.empty() && dir_exists(local_app / "CrashDumps")) {
        CleanupTarget t{};
        t.id = "crash_dumps";
        t.name = "Windows Crash Dumps";
        t.description = "Old application crash dump (.dmp) files safe to remove.";
        t.category = CleanupCategory::CrashDumps;
        t.paths.push_back(local_app / "CrashDumps");
        t.default_selected = true;
        targets.push_back(std::move(t));
    }

    if (!local_app.empty() && dir_exists(local_app / "Microsoft" / "Windows" / "Explorer")) {
        CleanupTarget t{};
        t.id = "thumb_cache";
        t.name = "Explorer Thumbnail Cache";
        t.description = "Only removes thumbcache_*.db files; Windows rebuilds thumbnails automatically.";
        t.category = CleanupCategory::ThumbnailCache;
        t.paths.push_back(local_app / "Microsoft" / "Windows" / "Explorer");
        t.filename_prefix = "thumbcache_";
        t.default_selected = true;
        targets.push_back(std::move(t));
    }

    if (!local_app.empty()) {
        CleanupTarget shader{};
        shader.id = "gpu_shader_cache";
        shader.name = "DirectX & GPU Shader Caches";
        shader.description = "Compiled D3D/NVIDIA/AMD shader caches. Games/apps rebuild them as needed.";
        shader.category = CleanupCategory::ShaderCache;
        shader.default_selected = true;
        for (const auto& candidate : {
                 local_app / "D3DSCache",
                 local_app / "NVIDIA" / "DXCache",
                 local_app / "NVIDIA" / "GLCache",
                 local_app / "AMD" / "DxCache",
             }) {
            if (dir_exists(candidate)) {
                shader.paths.push_back(candidate);
            }
        }
        if (!shader.paths.empty()) {
            targets.push_back(std::move(shader));
        }

        // Browser caches (CACHE ONLY — never cookies, history, sessions, or passwords)
        auto add_browser = [&](const char* id, const char* name, const std::filesystem::path& cache_dir) {
            if (dir_exists(cache_dir)) {
                CleanupTarget t{};
                t.id = id;
                t.name = name;
                t.description = "Web cache only. Cookies, logins, history, and bookmarks are never touched.";
                t.category = CleanupCategory::BrowserCache;
                t.paths.push_back(cache_dir);
                t.default_selected = true;
                targets.push_back(std::move(t));
            }
        };
        add_browser("chrome_cache", "Chrome Cache (cache only)",
                    local_app / "Google" / "Chrome" / "User Data" / "Default" / "Cache");
        add_browser("edge_cache", "Edge Cache (cache only)",
                    local_app / "Microsoft" / "Edge" / "User Data" / "Default" / "Cache");
        add_browser("brave_cache", "Brave Cache (cache only)",
                    local_app / "BraveSoftware" / "Brave-Browser" / "User Data" / "Default" / "Cache");

        const auto ff_profiles = local_app / "Mozilla" / "Firefox" / "Profiles";
        if (dir_exists(ff_profiles)) {
            CleanupTarget ff{};
            ff.id = "firefox_cache";
            ff.name = "Firefox Cache (cache only)";
            ff.description = "cache2 folders across Firefox profiles. Logins/bookmarks are untouched.";
            ff.category = CleanupCategory::BrowserCache;
            ff.default_selected = true;
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(ff_profiles, ec)) {
                const auto c2 = entry.path() / "cache2";
                if (dir_exists(c2)) {
                    ff.paths.push_back(c2);
                }
            }
            if (!ff.paths.empty()) {
                targets.push_back(std::move(ff));
            }
        }

        // Developer caches (opt-in)
        auto add_dev = [&](const char* id, const char* name, const char* desc, const std::filesystem::path& p) {
            if (dir_exists(p)) {
                CleanupTarget t{};
                t.id = id;
                t.name = name;
                t.description = desc;
                t.category = CleanupCategory::DevCache;
                t.paths.push_back(p);
                t.default_selected = false;
                targets.push_back(std::move(t));
            }
        };
        add_dev("npm_cache", "npm Cache", "Downloaded Node/npm package tarballs (%LOCALAPPDATA%\\npm-cache).",
                local_app / "npm-cache");
        add_dev("pip_cache", "pip Cache", "Downloaded Python wheel cache (%LOCALAPPDATA%\\pip\\cache).",
                local_app / "pip" / "cache");
        add_dev("nuget_cache", "NuGet HTTP Cache", "Cached NuGet v3 HTTP responses.",
                local_app / "NuGet" / "v3-cache");
        if (!user_profile.empty()) {
            add_dev("cargo_cache", "Cargo Registry Cache", "Cached Rust crate archives (~/.cargo/registry/cache).",
                    user_profile / ".cargo" / "registry" / "cache");
        }
    }

    // Recycle Bin (opt-in)
    {
        CleanupTarget rb{};
        rb.id = "recycle_bin";
        rb.name = "Windows Recycle Bin";
        rb.description = "Permanently empties items currently in the Recycle Bin.";
        rb.category = CleanupCategory::RecycleBin;
        rb.default_selected = false;
        rb.is_recycle_bin = true;
        targets.push_back(std::move(rb));
    }
#endif
    return targets;
}

void analyze_cleanup_targets(std::vector<CleanupTarget>& targets, std::atomic<bool>* cancel_flag) {
    for (auto& t : targets) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            return;
        }
        t.total_bytes = 0;
        t.file_count = 0;
        t.exists = false;

        if (t.is_recycle_bin) {
#ifdef _WIN32
            SHQUERYRBINFO info{};
            info.cbSize = sizeof(info);
            if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &info))) {
                t.total_bytes = static_cast<std::uint64_t>(info.i64Size);
                t.file_count = static_cast<std::uint64_t>(info.i64NumItems);
                t.exists = true;
            }
#endif
            continue;
        }

        for (const auto& p : t.paths) {
            if (dir_exists(p)) {
                t.exists = true;
                measure_dir(p, t.filename_prefix, t.total_bytes, t.file_count, cancel_flag, t.min_age_hours);
            }
        }
    }
}

std::vector<CleanupFilePreview> preview_cleanup_target(const CleanupTarget& target, std::size_t limit) {
    std::vector<CleanupFilePreview> out;
    if (target.is_recycle_bin || limit == 0) return out;
    for (const auto& root : target.paths) {
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec) || ec) continue;
        std::error_code walk_ec;
        std::filesystem::recursive_directory_iterator it(
            root, std::filesystem::directory_options::skip_permission_denied, walk_ec);
        const std::filesystem::recursive_directory_iterator end;
        for (; !walk_ec && it != end; it.increment(walk_ec)) {
            if (hb::is_link(it->path())) {
                it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec) || ec) { ec.clear(); continue; }
            if (!target.filename_prefix.empty()) {
                const std::string fn = hb::path_utf8(it->path().filename());
                if (fn.size() < target.filename_prefix.size()) continue;
                bool match = true;
                for (std::size_t i = 0; i < target.filename_prefix.size(); ++i) {
                    if (std::tolower(static_cast<unsigned char>(fn[i])) !=
                        std::tolower(static_cast<unsigned char>(target.filename_prefix[i]))) {
                        match = false;
                        break;
                    }
                }
                if (!match) continue;
            }
            if (too_new(it->path(), target.min_age_hours)) continue;
            const auto sz = it->file_size(ec);
            if (ec) { ec.clear(); continue; }
            out.push_back(CleanupFilePreview{it->path(), sz});
        }
    }
    std::sort(out.begin(), out.end(), [](const CleanupFilePreview& a, const CleanupFilePreview& b) {
        return a.bytes > b.bytes;
    });
    if (out.size() > limit) out.resize(limit);
    return out;
}

std::vector<ArtifactHit> find_empty_and_dev_artifacts(const std::filesystem::path& root,
                                                      std::size_t max_hits,
                                                      std::atomic<bool>* cancel_flag) {
    std::vector<ArtifactHit> out;
    if (root.empty() || max_hits == 0 || is_protected_system_path(hb::path_utf8(root))) return out;
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec) || ec) return out;

    auto is_dev_artifact = [](std::string_view name) -> bool {
        return name == "node_modules" || name == "__pycache__" || name == ".vs" ||
               name == "target" || name == "dist" || name == "build";
    };

    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) break;
        if (out.size() >= max_hits) break;
        std::error_code st_ec;
        const auto st = it->symlink_status(st_ec);
        if (st_ec || hb::is_link(it->path())) {
            it.disable_recursion_pending();
            continue;
        }
        if (!std::filesystem::is_directory(st)) continue;

        const std::string fname = hb::path_utf8(it->path().filename());
        if (is_dev_artifact(fname)) {
            std::uint64_t bytes = 0, files = 0;
            measure_dir(it->path(), {}, bytes, files, cancel_flag);
            out.push_back(ArtifactHit{it->path(), fname, bytes});
            it.disable_recursion_pending();
            continue;
        }

        std::error_code em_ec;
        if (std::filesystem::is_empty(it->path(), em_ec) && !em_ec) {
            out.push_back(ArtifactHit{it->path(), "Empty Folder", 0});
        }
    }

    std::sort(out.begin(), out.end(), [](const ArtifactHit& a, const ArtifactHit& b) {
        if (a.bytes != b.bytes) return a.bytes > b.bytes;
        return hb::path_utf8(a.path) < hb::path_utf8(b.path);
    });
    return out;
}

CleanupReport clean_target(const CleanupTarget& target, std::atomic<bool>* cancel_flag) {
    CleanupReport report{};
    if (target.is_recycle_bin) {
#ifdef _WIN32
        SHQUERYRBINFO info{};
        info.cbSize = sizeof(info);
        if (SUCCEEDED(SHQueryRecycleBinW(nullptr, &info))) {
            const HRESULT hr = SHEmptyRecycleBinW(
                nullptr, nullptr,
                SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
            if (SUCCEEDED(hr)) {
                report.bytes_freed = static_cast<std::uint64_t>(info.i64Size);
                report.files_removed = static_cast<std::uint64_t>(info.i64NumItems);
            }
        }
#endif
        return report;
    }

    for (const auto& p : target.paths) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            break;
        }
        clean_dir(p, target.filename_prefix, report, cancel_flag, target.min_age_hours);
    }
    return report;
}

} // namespace hb::disk
