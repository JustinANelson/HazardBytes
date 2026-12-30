#pragma once

#include "hb/toolbox/downloader.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace hb::toolbox {

enum class AppStatus : std::uint8_t {
    AvailableLocal = 0,
    Downloadable = 1,
    ComingSoon = 2,
};

struct AppCatalogEntry {
    std::string id;
    std::string name;
    std::string version;
    std::string tagline;
    std::string exe_name;
    std::vector<std::string> extra_files; // Companion DLLs/assets packaged alongside exe_name (e.g. pdfium.dll)
    std::string download_url;
    std::string sha256;
    std::uint64_t size_hint_bytes = 0;
    bool coming_soon = false;
};

struct EphemeralRunResult {
    bool launched = false;
    bool cleaned_up = false;
    std::string error;
};

struct RecommendedAppEntry {
    std::string id;
    std::string name;
    std::string category;
    std::string why;
    std::string winget_id;
    std::string homepage_url;
    std::vector<std::string> exe_candidates;
    std::vector<std::string> known_subdirs;
};

// URL of a file in one exact release. GitHub's "releases/latest" skips pre-releases, so it can
// serve older builds than the Toolbox asking for them.
std::string release_asset_url(std::string_view tag, std::string_view filename);
std::vector<AppCatalogEntry> default_catalog();
// Same catalog, downloading from a different release tag.
std::vector<AppCatalogEntry> catalog_for_release(std::vector<AppCatalogEntry> catalog, std::string_view tag);
std::vector<RecommendedAppEntry> default_recommended_apps();
std::filesystem::path detect_recommended_app_exe(const RecommendedAppEntry& app,
                                                 const std::filesystem::path& toolbox_dir,
                                                 const std::filesystem::path& custom_repo_dir = {},
                                                 const std::filesystem::path& linked_override = {});
std::string derive_sibling_url(std::string_view base_url, std::string_view filename);
std::filesystem::path managed_app_dir(const std::string& app_id, bool portable);
std::filesystem::path find_local_app_exe(const AppCatalogEntry& app,
                                         const std::filesystem::path& toolbox_dir,
                                         bool portable,
                                         const std::filesystem::path& custom_repo_dir = {});
struct UsbKitResult {
    bool ok = false;
    int files_copied = 0;
    std::string error;
};

DownloadResult download_app_with_deps(const AppCatalogEntry& app,
                                      const std::filesystem::path& dest_dir,
                                      std::atomic<bool>* cancel_flag = nullptr,
                                      DownloadProgress* progress = nullptr,
                                      bool strict_sha256 = true);

UsbKitResult export_offline_usb_kit(const std::vector<AppCatalogEntry>& catalog,
                                    const std::filesystem::path& toolbox_exe,
                                    const std::filesystem::path& toolbox_dir,
                                    bool portable,
                                    const std::filesystem::path& custom_repo_dir,
                                    const std::filesystem::path& dest_dir,
                                    const std::vector<std::filesystem::path>& extra_portable_exes = {});
enum class VerifyState : std::uint8_t {
    Unchecked = 0,
    Verified = 1,
    Mismatch = 2,
};

VerifyState verify_local_manifest(const std::filesystem::path& exe_path,
                                  const std::unordered_map<std::string, std::string>& sums);
std::string read_exe_product_version(const std::filesystem::path& exe_path);
void cleanup_stale_old_binary(const std::filesystem::path& current_exe);
bool self_update_executable(const std::filesystem::path& current_exe,
                            const std::string& download_url,
                            std::string_view expected_sha256,
                            std::string* error_out = nullptr);
bool launch_process(const std::filesystem::path& exe_path,
                    const std::string& args,
                    bool wait_for_exit = false,
                    std::string* error_out = nullptr);

EphemeralRunResult run_once_ephemeral(const AppCatalogEntry& app,
                                      const std::filesystem::path& source_exe_or_empty,
                                      const std::string& url_fallback,
                                      std::string_view expected_sha256,
                                      const std::string& extra_args,
                                      std::atomic<bool>* cancel_flag = nullptr,
                                      DownloadProgress* progress = nullptr);

} // namespace hb::toolbox
