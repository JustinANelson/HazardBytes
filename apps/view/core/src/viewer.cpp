#include "hb/view/viewer.hpp"
#include "hb/files.hpp"
#include "hb/image_io.hpp"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <limits>
#include <new>
#include <string_view>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace hb::view {
namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool is_supported_image_ext(std::string_view ext) {
    const std::string low = to_lower_ascii(ext);
    return low == ".jpg" || low == ".jpeg" || low == ".png" || low == ".bmp" ||
           low == ".gif" || low == ".tga" || low == ".psd" || low == ".hdr";
}

std::string format_name_from_ext(std::string_view ext) {
    const std::string low = to_lower_ascii(ext);
    if (low == ".jpg" || low == ".jpeg") return "JPEG";
    if (low == ".png") return "PNG";
    if (low == ".bmp") return "BMP";
    if (low == ".gif") return "GIF";
    if (low == ".tga") return "TGA";
    if (low == ".psd") return "PSD";
    if (low == ".hdr") return "HDR";
    return "IMAGE";
}

std::uint16_t read_u16(const std::uint8_t* p, bool le) {
    return le ? static_cast<std::uint16_t>(p[0] | (p[1] << 8))
              : static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

std::uint32_t read_u32(const std::uint8_t* p, bool le) {
    return le ? (static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                 (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24))
              : ((static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
                 (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]));
}

int read_jpeg_exif_orientation(const std::uint8_t* data, std::size_t size) {
    if (!data || size < 14 || data[0] != 0xFF || data[1] != 0xD8) return 1;
    std::size_t pos = 2;
    while (pos + 4 <= size) {
        if (data[pos] != 0xFF) break;
        while (pos < size && data[pos] == 0xFF) ++pos;
        if (pos >= size) break;
        const std::uint8_t marker = data[pos++];
        if (marker == 0xDA || marker == 0xD9) break;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (pos + 2 > size) break;
        const std::size_t seg_len = read_u16(data + pos, false);
        if (seg_len < 2 || pos + seg_len > size) break;
        if (marker == 0xE1 && seg_len >= 16) {
            const std::uint8_t* pl = data + pos + 2;
            const std::size_t plen = seg_len - 2;
            if (plen >= 14 && std::memcmp(pl, "Exif\0\0", 6) == 0) {
                const std::uint8_t* tiff = pl + 6;
                const std::size_t tlen = plen - 6;
                const bool le = (tiff[0] == 'I' && tiff[1] == 'I');
                if (!le && !(tiff[0] == 'M' && tiff[1] == 'M')) return 1;
                if (read_u16(tiff + 2, le) != 0x002A) return 1;
                const std::size_t ifd = read_u32(tiff + 4, le);
                if (ifd + 2 > tlen) return 1;
                const std::uint16_t cnt = read_u16(tiff + ifd, le);
                for (std::uint16_t i = 0; i < cnt && ifd + 2 + (i + 1) * 12 <= tlen; ++i) {
                    const std::size_t ep = ifd + 2 + i * 12;
                    if (read_u16(tiff + ep, le) == 0x0112) {
                        const std::uint16_t v = read_u16(tiff + ep + 8, le);
                        return (v >= 1 && v <= 8) ? static_cast<int>(v) : 1;
                    }
                }
                return 1;
            }
        }
        pos += seg_len;
    }
    return 1;
}

void apply_orientation(DecodedImage& img, int orientation) {
    if (orientation <= 1 || orientation > 8 || img.empty()) return;
    const int w = img.info.width, h = img.info.height;
    const bool swap_wh = (orientation >= 5 && orientation <= 8);
    const int nw = swap_wh ? h : w;
    const int nh = swap_wh ? w : h;
    std::vector<std::uint8_t> dst(static_cast<std::size_t>(nw) * nh * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int dx = x, dy = y;
            switch (orientation) {
                case 2: dx = w - 1 - x; dy = y; break;
                case 3: dx = w - 1 - x; dy = h - 1 - y; break;
                case 4: dx = x; dy = h - 1 - y; break;
                case 5: dx = y; dy = x; break;
                case 6: dx = h - 1 - y; dy = x; break;
                case 7: dx = h - 1 - y; dy = w - 1 - x; break;
                case 8: dx = y; dy = w - 1 - x; break;
                default: break;
            }
            std::memcpy(dst.data() + (static_cast<std::size_t>(dy) * nw + dx) * 4u,
                        img.rgba.data() + (static_cast<std::size_t>(y) * w + x) * 4u, 4u);
        }
    }
    img.rgba = std::move(dst);
    img.info.width = nw;
    img.info.height = nh;
}

bool natural_less(std::string_view a, std::string_view b) {
    std::size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[j]);
        if (std::isdigit(ca) && std::isdigit(cb)) {
            std::size_t ia = i, jb = j;
            while (ia < a.size() && std::isdigit(static_cast<unsigned char>(a[ia]))) ++ia;
            while (jb < b.size() && std::isdigit(static_cast<unsigned char>(b[jb]))) ++jb;
            // Compare ignoring leading zeros
            std::size_t sa = i, sb = j;
            while (sa < ia && a[sa] == '0') ++sa;
            while (sb < jb && b[sb] == '0') ++sb;
            if ((ia - sa) != (jb - sb)) return (ia - sa) < (jb - sb);
            while (sa < ia && sb < jb) {
                if (a[sa] != b[sb]) return a[sa] < b[sb];
                ++sa; ++sb;
            }
            if ((ia - i) != (jb - j)) return (ia - i) < (jb - j);
            i = ia; j = jb;
        } else {
            const int la = std::tolower(ca), lb = std::tolower(cb);
            if (la != lb) return la < lb;
            ++i; ++j;
        }
    }
    return i == a.size() && j < b.size();
}

} // namespace

static DecodedImage decode_file(const std::filesystem::path& path, bool auto_orient) {
    DecodedImage out{};
    out.info.path = path;
    out.info.format_name = format_name_from_ext(hb::path_utf8(path.extension()));

    std::error_code ec;
    out.info.file_bytes = std::filesystem::file_size(path, ec);
    if (ec) return out;

    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return out;
    const std::streamsize sz = in.tellg();
    if (sz <= 0 || sz > std::numeric_limits<int>::max()) return out; // the decoder counts in int
    in.seekg(0, std::ios::beg);
    std::vector<unsigned char> raw(static_cast<std::size_t>(sz));
    if (!in.read(reinterpret_cast<char*>(raw.data()), sz)) return out;

    int w = 0, h = 0, ch = 0;
    unsigned char* pixels = stbi_load_from_memory(raw.data(), static_cast<int>(raw.size()), &w, &h, &ch, 4);
    if (!pixels || w <= 0 || h <= 0) return out;

    out.info.width = w;
    out.info.height = h;
    out.rgba.assign(pixels, pixels + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    stbi_image_free(pixels);

    out.info.exif_orientation = read_jpeg_exif_orientation(raw.data(), raw.size());
    if (auto_orient && out.info.exif_orientation >= 2 && out.info.exif_orientation <= 8) {
        apply_orientation(out, out.info.exif_orientation);
    }
    return out;
}

DecodedImage load_image_rgba(const std::filesystem::path& path, bool auto_orient) {
    try {
        return decode_file(path, auto_orient);
    } catch (const std::bad_alloc&) { // too big for this computer; also reached from a background thread
        return {};
    }
}

DecodedImage shrink_to_side(const DecodedImage& img, int max_side) {
    DecodedImage out{};
    const int w = img.info.width, h = img.info.height;
    if (img.empty() || max_side <= 0 || std::max(w, h) <= max_side) return out;
    const int f = (std::max(w, h) + max_side - 1) / max_side;
    out.info = img.info;
    out.info.width = std::max(1, w / f);
    out.info.height = std::max(1, h / f);
    out.rgba.resize(static_cast<std::size_t>(out.info.width) * out.info.height * 4u);
    const unsigned count = static_cast<unsigned>(std::min(f, w)) * static_cast<unsigned>(std::min(f, h));
    for (int y = 0; y < out.info.height; ++y) {
        for (int x = 0; x < out.info.width; ++x) {
            unsigned long long sum[4]{};
            for (int sy = y * f; sy < std::min(h, y * f + f); ++sy) {
                const std::uint8_t* p = img.rgba.data() + (static_cast<std::size_t>(sy) * w + static_cast<std::size_t>(x) * f) * 4u;
                for (int sx = x * f; sx < std::min(w, x * f + f); ++sx, p += 4) {
                    for (int c = 0; c < 4; ++c) sum[c] += p[c];
                }
            }
            std::uint8_t* d = out.rgba.data() + (static_cast<std::size_t>(y) * out.info.width + x) * 4u;
            for (int c = 0; c < 4; ++c) d[c] = static_cast<std::uint8_t>(std::min<unsigned long long>(255, sum[c] / count));
        }
    }
    return out;
}

std::vector<std::filesystem::path> list_sibling_images(const std::filesystem::path& path_or_dir) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::is_directory(path_or_dir, ec)
                                          ? path_or_dir
                                          : path_or_dir.parent_path();
    if (dir.empty() || !std::filesystem::is_directory(dir, ec)) return out;
    std::filesystem::directory_iterator it(dir, std::filesystem::directory_options::skip_permission_denied, ec);
    for (const std::filesystem::directory_iterator end; !ec && it != end; it.increment(ec)) { // ++ would throw if the drive goes away
        std::error_code file_ec;
        if (it->is_regular_file(file_ec) && !file_ec && is_supported_image_ext(hb::path_utf8(it->path().extension()))) {
            out.push_back(it->path());
        }
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return natural_less(hb::path_utf8(a.filename()), hb::path_utf8(b.filename()));
    });
    return out;
}

void rotate_image_90(DecodedImage& img, bool cw) {
    apply_orientation(img, cw ? 6 : 8);
}

void flip_image(DecodedImage& img, bool horizontal) {
    apply_orientation(img, horizontal ? 2 : 4);
}

bool save_image_png(const DecodedImage& img, const std::filesystem::path& out_path) {
    if (img.empty()) return false;
    return hb::write_rgba_png(out_path, img.info.width, img.info.height, img.rgba.data());
}

bool copy_image_to_clipboard(const DecodedImage& img) {
#ifdef _WIN32
    if (img.empty()) return false;
    const std::size_t count = static_cast<std::size_t>(img.info.width) * static_cast<std::size_t>(img.info.height);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + count * 4u);
    if (!hMem) return false;
    auto* ptr = static_cast<std::uint8_t*>(GlobalLock(hMem));
    if (!ptr) { GlobalFree(hMem); return false; }
    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(BITMAPINFOHEADER);
    bi.biWidth = img.info.width;
    bi.biHeight = -img.info.height;
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;
    std::memcpy(ptr, &bi, sizeof(bi));
    auto* dst = ptr + sizeof(bi);
    for (std::size_t i = 0; i < count; ++i) {
        dst[i * 4 + 0] = img.rgba[i * 4 + 2];
        dst[i * 4 + 1] = img.rgba[i * 4 + 1];
        dst[i * 4 + 2] = img.rgba[i * 4 + 0];
        dst[i * 4 + 3] = 255;
    }
    GlobalUnlock(hMem);
    if (!OpenClipboard(nullptr)) { GlobalFree(hMem); return false; }
    EmptyClipboard();
    const bool ok = SetClipboardData(CF_DIB, hMem) != nullptr;
    CloseClipboard();
    if (!ok) GlobalFree(hMem);
    return ok;
#else
    (void)img;
    return false;
#endif
}

ImagePrefetcher::~ImagePrefetcher() {
    cancel();
}

void ImagePrefetcher::cancel() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        wanted_.clear();
    }
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();
    stop_ = false;
}

void ImagePrefetcher::request(const std::filesystem::path& path) {
    if (path.empty()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool under_way = busy_ == path || (has_cached_ && cached_path_ == path);
        wanted_ = under_way ? std::filesystem::path{} : path;
        if (under_way) return;
    }
    if (!worker_.joinable()) worker_ = std::thread([this] { run(); });
    changed_.notify_all();
}

void ImagePrefetcher::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        changed_.wait(lock, [this] { return stop_ || !wanted_.empty(); });
        if (stop_) return;
        busy_ = std::move(wanted_);
        wanted_.clear();
        const auto path = busy_;
        lock.unlock();
        DecodedImage img = load_image_rgba(path, true);
        lock.lock();
        busy_.clear();
        if (!img.empty()) {
            cached_path_ = path;
            cached_img_ = std::move(img);
            has_cached_ = true;
        }
        changed_.notify_all();
    }
}

bool ImagePrefetcher::take_if_ready(const std::filesystem::path& path, DecodedImage& out_img) {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [&] { return busy_ != path; });
    if (!has_cached_ || cached_path_ != path) return false;
    out_img = std::move(cached_img_);
    cached_path_.clear();
    has_cached_ = false;
    return true;
}

} // namespace hb::view
