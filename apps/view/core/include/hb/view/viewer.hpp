#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace hb::view {

struct ImageInfo {
    std::filesystem::path path;
    int width = 0;
    int height = 0;
    std::uint64_t file_bytes = 0;
    int exif_orientation = 1;
    std::string format_name;
};

struct DecodedImage {
    ImageInfo info;
    std::vector<std::uint8_t> rgba; // top-down tightly packed width * height * 4

    bool empty() const noexcept { return info.width <= 0 || info.height <= 0 || rgba.empty(); }
};

DecodedImage load_image_rgba(const std::filesystem::path& path, bool auto_orient = true);
std::vector<std::filesystem::path> list_sibling_images(const std::filesystem::path& path_or_dir);

void rotate_image_90(DecodedImage& img, bool cw);
void flip_image(DecodedImage& img, bool horizontal);
bool save_image_png(const DecodedImage& img, const std::filesystem::path& out_path);
bool copy_image_to_clipboard(const DecodedImage& img);

// Cancellable single-slot background prefetcher for zero-lag arrow-key browsing.
class ImagePrefetcher {
public:
    ImagePrefetcher() = default;
    ~ImagePrefetcher();

    ImagePrefetcher(const ImagePrefetcher&) = delete;
    ImagePrefetcher& operator=(const ImagePrefetcher&) = delete;

    void request(const std::filesystem::path& path);
    bool take_if_ready(const std::filesystem::path& path, DecodedImage& out_img);
    void cancel();

private:
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    std::filesystem::path cached_path_;
    DecodedImage cached_img_;
    bool has_cached_ = false;
    std::thread worker_;
};

} // namespace hb::view
