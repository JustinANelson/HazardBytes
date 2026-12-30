#include "hb/convert/converter.hpp"
#include "hb/files.hpp"
#include "hb/fs_links.hpp"
#include "hb/image_io.hpp"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_image_write.h" // implementation lives in hb_common/src/image_io.cpp

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sstream>
#include <cwctype>
#include <fstream>
#include <limits>
#include <new>
#include <vector>

namespace hb::convert {
namespace {

void write_stream_cb(void* ctx, void* data, int size) {
    auto* out = static_cast<std::string*>(ctx);
    if (out != nullptr && data != nullptr && size > 0) {
        out->append(static_cast<const char*>(data), static_cast<std::size_t>(size));
    }
}

void write_vec_cb(void* ctx, void* data, int size) {
    auto* buf = static_cast<std::vector<std::uint8_t>*>(ctx);
    if (buf != nullptr && data != nullptr && size > 0) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        buf->insert(buf->end(), bytes, bytes + size);
    }
}

std::uint16_t read_u16_end(const std::uint8_t* p, bool le) {
    return le ? static_cast<std::uint16_t>(p[0] | (p[1] << 8))
              : static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

std::uint32_t read_u32_end(const std::uint8_t* p, bool le) {
    return le ? (static_cast<std::uint32_t>(p[0]) |
                 (static_cast<std::uint32_t>(p[1]) << 8) |
                 (static_cast<std::uint32_t>(p[2]) << 16) |
                 (static_cast<std::uint32_t>(p[3]) << 24))
              : ((static_cast<std::uint32_t>(p[0]) << 24) |
                 (static_cast<std::uint32_t>(p[1]) << 16) |
                 (static_cast<std::uint32_t>(p[2]) << 8) |
                 static_cast<std::uint32_t>(p[3]));
}

// Which source pixels make up each target pixel. When shrinking, all of them count: looking at only the
// nearest ones makes thin lines and lettering disappear.
struct Weights {
    std::vector<int> first;
    std::vector<std::vector<float>> share;
};

Weights resize_weights(int from, int to) {
    Weights w;
    w.first.resize(static_cast<std::size_t>(to));
    w.share.resize(static_cast<std::size_t>(to));
    const double ratio = static_cast<double>(from) / to;
    const double reach = std::max(1.0, ratio);
    for (int i = 0; i < to; ++i) {
        const double center = (i + 0.5) * ratio - 0.5;
        const int lo = std::clamp(static_cast<int>(std::ceil(center - reach)), 0, from - 1);
        const int hi = std::clamp(static_cast<int>(std::floor(center + reach)), lo, from - 1);
        auto& share = w.share[static_cast<std::size_t>(i)];
        double total = 0.0;
        for (int k = lo; k <= hi; ++k) {
            const double v = std::max(0.0, 1.0 - std::abs(k - center) / reach);
            share.push_back(static_cast<float>(v));
            total += v;
        }
        if (total <= 0.0) { share.assign(1, 1.0f); total = 1.0; }
        for (float& v : share) v = static_cast<float>(v / total);
        w.first[static_cast<std::size_t>(i)] = lo;
    }
    return w;
}

std::vector<std::uint8_t> resize_rgba(const std::uint8_t* src, int sw, int sh, int dw, int dh) {
    std::vector<std::uint8_t> dst(static_cast<std::size_t>(dw) * static_cast<std::size_t>(dh) * 4u);
    const Weights across = resize_weights(sw, dw), down = resize_weights(sh, dh);
    std::size_t tallest = 1;
    for (const auto& s : down.share) tallest = std::max(tallest, s.size());
    // Source rows already resized across, as they are needed for the next target rows too. Colors are weighted
    // by their opacity, so whatever color hides in transparent pixels does not show at the edges.
    std::vector<std::vector<float>> rows(tallest, std::vector<float>(static_cast<std::size_t>(dw) * 4u));
    std::vector<int> row_in(tallest, -1);
    std::vector<float> sum(static_cast<std::size_t>(dw) * 4u);
    for (int y = 0; y < dh; ++y) {
        std::fill(sum.begin(), sum.end(), 0.0f);
        const auto& vshare = down.share[static_cast<std::size_t>(y)];
        for (std::size_t k = 0; k < vshare.size(); ++k) {
            const int sy = down.first[static_cast<std::size_t>(y)] + static_cast<int>(k);
            const std::size_t slot = static_cast<std::size_t>(sy) % tallest;
            auto& row = rows[slot];
            if (row_in[slot] != sy) {
                row_in[slot] = sy;
                const std::uint8_t* line = src + static_cast<std::size_t>(sy) * sw * 4u;
                for (int x = 0; x < dw; ++x) {
                    const auto& share = across.share[static_cast<std::size_t>(x)];
                    const std::uint8_t* p = line + static_cast<std::size_t>(across.first[static_cast<std::size_t>(x)]) * 4u;
                    float r = 0, g = 0, b = 0, a = 0;
                    for (const float v : share) {
                        const float pa = v * p[3];
                        r += pa * p[0]; g += pa * p[1]; b += pa * p[2]; a += pa;
                        p += 4;
                    }
                    float* d = row.data() + static_cast<std::size_t>(x) * 4u;
                    d[0] = r; d[1] = g; d[2] = b; d[3] = a;
                }
            }
            const float v = vshare[k];
            for (std::size_t n = 0; n < sum.size(); ++n) sum[n] += v * row[n];
        }
        std::uint8_t* d = dst.data() + static_cast<std::size_t>(y) * dw * 4u;
        for (std::size_t n = 0; n < sum.size(); n += 4) {
            const float a = sum[n + 3];
            for (std::size_t c = 0; c < 3; ++c) {
                d[n + c] = a > 0.0f ? static_cast<std::uint8_t>(std::clamp(sum[n + c] / a + 0.5f, 0.0f, 255.0f)) : 0;
            }
            d[n + 3] = static_cast<std::uint8_t>(std::clamp(a + 0.5f, 0.0f, 255.0f));
        }
    }
    return dst;
}

// JPG and BMP have no transparency. Without this, see-through areas come out black.
void put_on_white(std::uint8_t* rgba, int w, int h) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    for (std::size_t i = 0; i < n; ++i, rgba += 4) {
        const unsigned a = rgba[3];
        if (a == 255) continue;
        for (int c = 0; c < 3; ++c) rgba[c] = static_cast<std::uint8_t>((rgba[c] * a + 255u * (255u - a) + 127u) / 255u);
        rgba[3] = 255;
    }
}

struct FreePixels {
    void operator()(unsigned char* p) const { stbi_image_free(p); }
};
using Pixels = std::unique_ptr<unsigned char, FreePixels>;

// What the encoders can take: they count bytes in int, and JPG sides have 16 bits.
bool size_is_possible(int w, int h, OutputFormat format, std::string* why) {
    const bool ok = static_cast<std::int64_t>(w) * h * 4 < std::numeric_limits<int>::max() - 1024 * 1024 &&
                    (format != OutputFormat::Jpg || std::max(w, h) <= 65500);
    if (!ok && why != nullptr) *why = "The result would be too large (" + std::to_string(w) + " x " + std::to_string(h) + ").";
    return ok;
}

bool encode_jpg_mem(const std::uint8_t* rgba, int w, int h, int q, std::vector<std::uint8_t>& out_buf) {
    out_buf.clear();
    return stbi_write_jpg_to_func(write_vec_cb, &out_buf, w, h, 4, rgba, std::clamp(q, 10, 100)) != 0 && !out_buf.empty();
}

} // namespace

const char* output_format_ext(OutputFormat fmt) {
    switch (fmt) {
        case OutputFormat::Jpg: return ".jpg";
        case OutputFormat::Png: return ".png";
        case OutputFormat::Bmp: return ".bmp";
    }
    return ".jpg";
}

int read_jpeg_exif_orientation(const std::uint8_t* data, std::size_t size) {
    if (data == nullptr || size < 14 || data[0] != 0xFF || data[1] != 0xD8) {
        return 1;
    }

    std::size_t pos = 2;
    while (pos + 4 <= size) {
        if (data[pos] != 0xFF) break;
        while (pos < size && data[pos] == 0xFF) ++pos;
        if (pos >= size) break;
        const std::uint8_t marker = data[pos++];
        if (marker == 0xDA || marker == 0xD9) break; // SOS or EOI
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (pos + 2 > size) break;
        const std::size_t seg_len = read_u16_end(data + pos, false);
        if (seg_len < 2 || pos + seg_len > size) break;

        if (marker == 0xE1 && seg_len >= 16) {
            const std::uint8_t* payload = data + pos + 2;
            const std::size_t plen = seg_len - 2;
            if (plen >= 14 && std::memcmp(payload, "Exif\0\0", 6) == 0) {
                const std::uint8_t* tiff = payload + 6;
                const std::size_t tlen = plen - 6;
                bool le = false;
                if (tiff[0] == 'I' && tiff[1] == 'I') le = true;
                else if (tiff[0] == 'M' && tiff[1] == 'M') le = false;
                else return 1;

                if (read_u16_end(tiff + 2, le) != 0x002A) return 1;
                const std::size_t ifd_off = read_u32_end(tiff + 4, le);
                if (ifd_off + 2 > tlen) return 1;
                const std::uint16_t count = read_u16_end(tiff + ifd_off, le);
                std::size_t epos = ifd_off + 2;
                for (std::uint16_t i = 0; i < count && epos + 12 <= tlen; ++i, epos += 12) {
                    const std::uint16_t tag = read_u16_end(tiff + epos, le);
                    if (tag == 0x0112) {
                        const std::uint16_t val = read_u16_end(tiff + epos + 8, le);
                        if (val >= 1 && val <= 8) return static_cast<int>(val);
                        return 1;
                    }
                }
                return 1;
            }
        }
        pos += seg_len;
    }
    return 1;
}

std::vector<std::uint8_t> apply_exif_orientation_rgba(const std::uint8_t* src,
                                                      int w,
                                                      int h,
                                                      int orientation,
                                                      int& out_w,
                                                      int& out_h) {
    if (src == nullptr || w <= 0 || h <= 0 || orientation <= 1 || orientation > 8) {
        out_w = w;
        out_h = h;
        return {};
    }

    const bool swap_dims = (orientation >= 5 && orientation <= 8);
    out_w = swap_dims ? h : w;
    out_h = swap_dims ? w : h;

    std::vector<std::uint8_t> dst(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4u);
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
            const std::size_t si = (static_cast<std::size_t>(y) * w + x) * 4u;
            const std::size_t di = (static_cast<std::size_t>(dy) * out_w + dx) * 4u;
            std::memcpy(dst.data() + di, src + si, 4u);
        }
    }
    return dst;
}

std::string format_output_stem(std::string_view tmpl, std::string_view src_stem, int w, int h, int seq) {
    std::string out = tmpl.empty() ? std::string("{name}_hb") : std::string(tmpl);
    auto replace_all = [&](std::string_view key, const std::string& val) {
        std::size_t pos = 0;
        while ((pos = out.find(key, pos)) != std::string::npos) {
            out.replace(pos, key.size(), val);
            pos += val.size();
        }
    };
    const std::time_t now = std::time(nullptr);
    std::tm tm_b{};
#ifdef _WIN32
    localtime_s(&tm_b, &now);
#else
    localtime_r(&now, &tm_b);
#endif
    char date_buf[16];
    std::snprintf(date_buf, sizeof(date_buf), "%04d-%02d-%02d", tm_b.tm_year + 1900, tm_b.tm_mon + 1, tm_b.tm_mday);
    char seq_buf[16];
    std::snprintf(seq_buf, sizeof(seq_buf), "%03d", seq);
    replace_all("{name}", std::string(src_stem));
    replace_all("{w}", std::to_string(w));
    replace_all("{h}", std::to_string(h));
    replace_all("{seq}", seq_buf);
    replace_all("{date}", date_buf);
    return out;
}

std::string format_output_stem_ex(const ConvertOptions& opts, std::string_view src_stem, int w, int h, int seq) {
    std::string stem(src_stem);
    if (!opts.rename_find.empty()) {
        std::size_t pos = 0;
        while ((pos = stem.find(opts.rename_find, pos)) != std::string::npos) {
            stem.replace(pos, opts.rename_find.size(), opts.rename_replace);
            pos += opts.rename_replace.size();
        }
    }
    return format_output_stem(opts.name_template, stem, w, h, seq);
}

void compute_target_dimensions(int sw, int sh, const ConvertOptions& opts, int& ow, int& oh) {
    ow = std::max(1, sw);
    oh = std::max(1, sh);
    if (sw <= 0 || sh <= 0) return;

    switch (opts.resize_mode) {
        case ResizeMode::LongestEdge: {
            if (opts.max_dimension > 0) {
                const int long_edge = std::max(sw, sh);
                if (!opts.no_upscale || long_edge > opts.max_dimension) {
                    const float sc = static_cast<float>(opts.max_dimension) / static_cast<float>(long_edge);
                    ow = std::max(1, static_cast<int>(std::round(sw * sc)));
                    oh = std::max(1, static_cast<int>(std::round(sh * sc)));
                }
            }
            break;
        }
        case ResizeMode::Percentage: {
            const int pct = std::clamp(opts.scale_percent, 1, 500);
            if (pct != 100) {
                ow = std::max(1, static_cast<int>(std::round(sw * (pct / 100.0f))));
                oh = std::max(1, static_cast<int>(std::round(sh * (pct / 100.0f))));
            }
            break;
        }
        case ResizeMode::FitBox: {
            const int bw = std::max(1, opts.box_width);
            const int bh = std::max(1, opts.box_height);
            float sc = std::min(static_cast<float>(bw) / static_cast<float>(sw),
                                static_cast<float>(bh) / static_cast<float>(sh));
            if (opts.no_upscale && sc > 1.0f) sc = 1.0f;
            ow = std::max(1, static_cast<int>(std::round(sw * sc)));
            oh = std::max(1, static_cast<int>(std::round(sh * sc)));
            break;
        }
        case ResizeMode::ExactStretch: {
            const int bw = std::max(1, opts.box_width);
            const int bh = std::max(1, opts.box_height);
            if (!opts.no_upscale || bw < sw || bh < sh) {
                ow = opts.no_upscale ? std::min(sw, bw) : bw;
                oh = opts.no_upscale ? std::min(sh, bh) : bh;
            }
            break;
        }
    }
}

void apply_pixel_adjustments_rgba(std::vector<std::uint8_t>& rgba, int& w, int& h, const ConvertOptions& opts) {
    if (rgba.empty() || w <= 0 || h <= 0) return;

    // 1. Rotate (reuses EXIF orientation helper: 6=90 CW, 8=90 CCW, 3=180)
    if (opts.rotate != RotateMode::None) {
        const int orient = (opts.rotate == RotateMode::Cw90) ? 6
                         : (opts.rotate == RotateMode::Ccw90) ? 8
                         : 3;
        int nw = w, nh = h;
        auto rotated = apply_exif_orientation_rgba(rgba.data(), w, h, orient, nw, nh);
        if (!rotated.empty()) {
            rgba = std::move(rotated);
            w = nw;
            h = nh;
        }
    }

    // 2. Flip H / V
    if (opts.flip_h || opts.flip_v) {
        std::vector<std::uint8_t> flipped(rgba.size());
        for (int y = 0; y < h; ++y) {
            const int dy = opts.flip_v ? (h - 1 - y) : y;
            for (int x = 0; x < w; ++x) {
                const int dx = opts.flip_h ? (w - 1 - x) : x;
                std::memcpy(flipped.data() + (static_cast<std::size_t>(dy) * w + dx) * 4u,
                            rgba.data() + (static_cast<std::size_t>(y) * w + x) * 4u, 4u);
            }
        }
        rgba = std::move(flipped);
    }

    // 3. Grayscale + Brightness/Contrast
    const int br = std::clamp(opts.brightness, -50, 50);
    const int ct = std::clamp(opts.contrast, -50, 50);
    if (opts.grayscale || br != 0 || ct != 0) {
        const float br_off = static_cast<float>(br) * 2.55f;
        const float c_val = static_cast<float>(ct) * 2.55f;
        const float c_factor = (259.0f * (c_val + 255.0f)) / (255.0f * (259.0f - c_val));
        const std::size_t px_count = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
        for (std::size_t i = 0; i < px_count; ++i) {
            std::uint8_t* p = rgba.data() + i * 4u;
            float r = p[0], g = p[1], b = p[2];
            if (opts.grayscale) {
                const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                r = g = b = luma;
            }
            if (br != 0 || ct != 0) {
                r = c_factor * (r + br_off - 128.0f) + 128.0f;
                g = c_factor * (g + br_off - 128.0f) + 128.0f;
                b = c_factor * (b + br_off - 128.0f) + 128.0f;
            }
            p[0] = static_cast<std::uint8_t>(std::clamp(r + 0.5f, 0.0f, 255.0f));
            p[1] = static_cast<std::uint8_t>(std::clamp(g + 0.5f, 0.0f, 255.0f));
            p[2] = static_cast<std::uint8_t>(std::clamp(b + 0.5f, 0.0f, 255.0f));
        }
    }
}

static std::filesystem::path utf8_path(const std::string& s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::filesystem::path resolve_output_path(const std::filesystem::path& src,
                                          const std::filesystem::path& out_dir,
                                          const ConvertOptions& opts,
                                          const std::string& out_stem,
                                          const std::string& ext,
                                          bool& out_skip) {
    out_skip = false;
    std::filesystem::path target_dir = out_dir.empty() ? src.parent_path() : out_dir;
    if (!out_dir.empty() && opts.preserve_subfolders && !opts.base_input_root.empty()) {
        std::error_code ec;
        const auto rel = std::filesystem::relative(src.parent_path(), opts.base_input_root, ec);
        if (!ec && !rel.empty() && rel != "." && *rel.begin() != "..") {
            target_dir = out_dir / rel;
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(target_dir, ec);

    // The user's "If exists" choice covers files from earlier. A source picture, or something this same
    // batch has just written, is never replaced: a.png and a.jpg would otherwise end up as one a_hb.jpg.
    std::string stem = out_stem;
    for (char& ch : stem) { // "Replace with" may hold anything; ':' would even hide the picture inside another file
        if (static_cast<unsigned char>(ch) < 32 || std::string_view("<>:\"/\\|?*").find(ch) != std::string_view::npos) ch = '_';
    }
    const auto name = [&](int n) {
        return target_dir / utf8_path(stem + (n == 0 ? "" : " (" + std::to_string(n) + ")") + ext);
    };
    std::filesystem::path dst = name(0);
    const bool there = std::filesystem::exists(dst, ec) && !ec;
    if (opts.rename_only && dst == src) return dst; // keeps its name
    // "Skip" is about files from earlier too, not about another picture of this batch that ends up with the same name.
    const bool ours = opts.taken != nullptr && opts.taken->is_result(dst);
    if (there && !ours && opts.conflict_action == ConflictAction::Skip) {
        out_skip = true;
        return dst;
    }
    std::error_code same_ec;
    const bool is_source = there && std::filesystem::equivalent(dst, src, same_ec) && !same_ec;
    const bool may_replace = !there || (opts.conflict_action == ConflictAction::Overwrite && !is_source);
    if (may_replace && (opts.taken == nullptr || opts.taken->claim(dst, true))) return dst;
    for (int n = 1; n < 100000; ++n) {
        dst = name(n);
        if (!std::filesystem::exists(dst, ec) && !ec && (opts.taken == nullptr || opts.taken->claim(dst, true))) return dst;
    }
    out_skip = true;
    return dst;
}

static std::wstring name_key(const std::filesystem::path& p) {
    std::error_code ec;
    const auto full = std::filesystem::absolute(p, ec);
    std::wstring key = (ec ? p : full).lexically_normal().make_preferred().wstring();
#ifdef _WIN32
    CharLowerBuffW(key.data(), static_cast<DWORD>(key.size())); // accented letters too, unlike towlower()
#endif
    return key;
}

bool OutputNames::claim(const std::filesystem::path& p, bool is_result) {
    auto key = name_key(p);
    std::lock_guard<std::mutex> lock(mutex_);
    return names_.emplace(std::move(key), is_result).second;
}

bool OutputNames::is_result(const std::filesystem::path& p) {
    const auto key = name_key(p);
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = names_.find(key);
    return it != names_.end() && it->second;
}

static bool is_supported_ext(const std::filesystem::path& p) {
    std::string ext = hb::path_utf8(p.extension());
    for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp";
}

std::vector<std::filesystem::path> expand_image_paths(const std::vector<std::filesystem::path>& inputs) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (const auto& p : inputs) {
        if (std::filesystem::is_regular_file(p, ec) && !ec) {
            if (is_supported_ext(p)) out.push_back(p);
        } else if (std::filesystem::is_directory(p, ec) && !ec) {
            std::error_code walk_ec;
            std::filesystem::recursive_directory_iterator it(
                p, std::filesystem::directory_options::skip_permission_denied, walk_ec);
            const std::filesystem::recursive_directory_iterator end;
            for (; !walk_ec && it != end; it.increment(walk_ec)) {
                if (hb::is_link(it->path())) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (it->is_regular_file(ec) && !ec && is_supported_ext(it->path())) {
                    out.push_back(it->path());
                }
            }
        }
        ec.clear();
    }
    return out;
}

// Compact uppercase 5x7 pixel font for zero-dependency field stamp watermarks.
static std::uint8_t glyph_row(char c, int r) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    switch (c) {
        case '0': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; return g[r]; }
        case '1': { static constexpr std::uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; return g[r]; }
        case '2': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}; return g[r]; }
        case '3': { static constexpr std::uint8_t g[7]={0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}; return g[r]; }
        case '4': { static constexpr std::uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; return g[r]; }
        case '5': { static constexpr std::uint8_t g[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; return g[r]; }
        case '6': { static constexpr std::uint8_t g[7]={0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}; return g[r]; }
        case '7': { static constexpr std::uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; return g[r]; }
        case '8': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; return g[r]; }
        case '9': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}; return g[r]; }
        case '-': { static constexpr std::uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; return g[r]; }
        case '_': { static constexpr std::uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x00,0x1F}; return g[r]; }
        case '.': { static constexpr std::uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; return g[r]; }
        case ':': { static constexpr std::uint8_t g[7]={0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}; return g[r]; }
        case '/': { static constexpr std::uint8_t g[7]={0x01,0x02,0x02,0x04,0x08,0x08,0x10}; return g[r]; }
        case 'A': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; return g[r]; }
        case 'B': { static constexpr std::uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; return g[r]; }
        case 'C': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; return g[r]; }
        case 'D': { static constexpr std::uint8_t g[7]={0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}; return g[r]; }
        case 'E': { static constexpr std::uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; return g[r]; }
        case 'F': { static constexpr std::uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}; return g[r]; }
        case 'G': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}; return g[r]; }
        case 'H': { static constexpr std::uint8_t g[7]={0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; return g[r]; }
        case 'I': { static constexpr std::uint8_t g[7]={0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; return g[r]; }
        case 'J': { static constexpr std::uint8_t g[7]={0x07,0x02,0x02,0x02,0x12,0x12,0x0C}; return g[r]; }
        case 'K': { static constexpr std::uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; return g[r]; }
        case 'L': { static constexpr std::uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; return g[r]; }
        case 'M': { static constexpr std::uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; return g[r]; }
        case 'N': { static constexpr std::uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; return g[r]; }
        case 'O': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; return g[r]; }
        case 'P': { static constexpr std::uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; return g[r]; }
        case 'Q': { static constexpr std::uint8_t g[7]={0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}; return g[r]; }
        case 'R': { static constexpr std::uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; return g[r]; }
        case 'S': { static constexpr std::uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; return g[r]; }
        case 'T': { static constexpr std::uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; return g[r]; }
        case 'U': { static constexpr std::uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; return g[r]; }
        case 'V': { static constexpr std::uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; return g[r]; }
        case 'W': { static constexpr std::uint8_t g[7]={0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; return g[r]; }
        case 'X': { static constexpr std::uint8_t g[7]={0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; return g[r]; }
        case 'Y': { static constexpr std::uint8_t g[7]={0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; return g[r]; }
        case 'Z': { static constexpr std::uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; return g[r]; }
        default: return 0;
    }
}

void stamp_text_bottom_right_rgba(std::uint8_t* rgba, int w, int h, std::string_view text) {
    if (!rgba || w < 32 || h < 20 || text.empty()) return;
    const int scale = std::clamp(std::min(w, h) / 360, 1, 4);
    const int pad = 5 * scale;
    const int char_w = 6 * scale;
    const int box_w = std::min(w - pad * 2, static_cast<int>(text.size()) * char_w + pad * 2);
    const int box_h = 7 * scale + pad * 2;
    const int x0 = std::max(0, w - box_w - pad);
    const int y0 = std::max(0, h - box_h - pad);

    // Translucent dark backing plate
    for (int y = y0; y < std::min(h, y0 + box_h); ++y) {
        for (int x = x0; x < std::min(w, x0 + box_w); ++x) {
            std::uint8_t* px = rgba + (static_cast<std::size_t>(y) * w + x) * 4u;
            px[0] = static_cast<std::uint8_t>(px[0] * 35 / 100);
            px[1] = static_cast<std::uint8_t>(px[1] * 35 / 100);
            px[2] = static_cast<std::uint8_t>(px[2] * 35 / 100);
        }
    }

    // Crisp Hazard Amber text pixels
    for (std::size_t i = 0; i < text.size(); ++i) {
        const int gx = x0 + pad + static_cast<int>(i) * char_w;
        if (gx + 5 * scale >= w) break;
        for (int r = 0; r < 7; ++r) {
            const std::uint8_t bits = glyph_row(text[i], r);
            for (int col = 0; col < 5; ++col) {
                if (((bits >> (4 - col)) & 1u) == 0) continue;
                for (int sy = 0; sy < scale; ++sy) {
                    for (int sx = 0; sx < scale; ++sx) {
                        const int px_x = gx + col * scale + sx;
                        const int px_y = y0 + pad + r * scale + sy;
                        if (px_x >= 0 && px_x < w && px_y >= 0 && px_y < h) {
                            std::uint8_t* px = rgba + (static_cast<std::size_t>(px_y) * w + px_x) * 4u;
                            px[0] = 245; px[1] = 166; px[2] = 35; px[3] = 255;
                        }
                    }
                }
            }
        }
    }
}

static bool load_thumb(const std::filesystem::path& path,
                       int max_dim,
                       int& out_w,
                       int& out_h,
                       std::vector<std::uint8_t>& out_rgba) {
    out_w = out_h = 0;
    out_rgba.clear();
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamsize sz = in.tellg();
    if (sz <= 0) return false;
    in.seekg(0, std::ios::beg);
    std::vector<unsigned char> raw(static_cast<std::size_t>(sz));
    if (!in.read(reinterpret_cast<char*>(raw.data()), sz)) return false;

    int w = 0, h = 0, ch = 0;
    const Pixels hold(raw.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ? nullptr
                          : stbi_load_from_memory(raw.data(), static_cast<int>(raw.size()), &w, &h, &ch, 4));
    unsigned char* pixels = hold.get();
    if (!pixels || w <= 0 || h <= 0) return false;

    int tw = w, th = h;
    if (max_dim > 0 && std::max(w, h) > max_dim) {
        const float sc = static_cast<float>(max_dim) / static_cast<float>(std::max(w, h));
        tw = std::max(1, static_cast<int>(std::round(w * sc)));
        th = std::max(1, static_cast<int>(std::round(h * sc)));
    }
    if (tw != w || th != h) {
        out_rgba = resize_rgba(pixels, w, h, tw, th);
    } else {
        out_rgba.assign(pixels, pixels + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    }
    out_w = tw;
    out_h = th;
    return true;
}

bool load_image_rgba_thumb(const std::filesystem::path& path,
                           int max_dim,
                           int& out_w,
                           int& out_h,
                           std::vector<std::uint8_t>& out_rgba) {
    try {
        return load_thumb(path, max_dim, out_w, out_h, out_rgba);
    } catch (const std::bad_alloc&) {
        return false;
    }
}

static ConvertItemResult convert_one(const std::filesystem::path& src,
                                     const std::filesystem::path& out_dir,
                                     const ConvertOptions& opts) {
    ConvertItemResult res{};
    res.src = src;

    std::error_code ec;
    res.bytes_before = std::filesystem::file_size(src, ec);
    if (ec) {
        res.error = "Unable to stat source image.";
        return res;
    }

    const auto src_mtime = opts.preserve_timestamps ? std::filesystem::last_write_time(src, ec)
                                                    : std::filesystem::file_time_type{};
    const bool have_mtime = opts.preserve_timestamps && !ec;
    ec.clear();

    // FastStone-style Rename-Only mode: bypasses pixel decode/re-encode completely
    if (opts.rename_only) {
        const std::string out_stem = format_output_stem_ex(opts, hb::path_utf8(src.stem()), 0, 0, opts.seq_index);
        bool should_skip = false;
        res.dst = resolve_output_path(src, out_dir, opts, out_stem, hb::path_utf8(src.extension()), should_skip);
        if (should_skip) {
            res.ok = true;
            res.skipped = true;
            res.bytes_after = res.bytes_before;
            return res;
        }
        std::error_code cp_ec;
        if (res.dst != src) {
            std::filesystem::copy_file(src, res.dst, std::filesystem::copy_options::overwrite_existing, cp_ec);
            if (cp_ec) {
                res.error = "Failed copying renamed file.";
                return res;
            }
            if (have_mtime) std::filesystem::last_write_time(res.dst, src_mtime, cp_ec);
        }
        res.bytes_after = std::filesystem::file_size(res.dst, cp_ec);
        res.ok = true;
        return res;
    }

    std::ifstream in(src, std::ios::binary | std::ios::ate);
    if (!in) {
        res.error = "Unable to open source image.";
        return res;
    }
    const std::streamsize raw_sz = in.tellg();
    in.seekg(0, std::ios::beg);
    std::vector<unsigned char> raw(static_cast<std::size_t>(std::max<std::streamsize>(0, raw_sz)));
    if (!raw.empty()) in.read(reinterpret_cast<char*>(raw.data()), raw_sz);

    int w = 0, h = 0, ch = 0;
    const Pixels hold(raw.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ? nullptr
                          : stbi_load_from_memory(raw.data(), static_cast<int>(raw.size()), &w, &h, &ch, 4));
    unsigned char* pixels = hold.get();
    if (pixels == nullptr || w <= 0 || h <= 0) {
        res.error = "Unsupported or corrupted image file.";
        return res;
    }
    if (opts.format != OutputFormat::Png) put_on_white(pixels, w, h);

    std::vector<std::uint8_t> oriented;
    const std::uint8_t* work_rgba = pixels;
    int work_w = w, work_h = h;
    res.exif_orientation = opts.auto_orient ? read_jpeg_exif_orientation(raw.data(), raw.size()) : 1;
    if (res.exif_orientation >= 2 && res.exif_orientation <= 8) {
        int nw = w, nh = h;
        oriented = apply_exif_orientation_rgba(pixels, w, h, res.exif_orientation, nw, nh);
        if (!oriented.empty()) {
            work_rgba = oriented.data();
            work_w = nw;
            work_h = nh;
        }
    }
    res.orig_w = work_w;
    res.orig_h = work_h;

    int ow = work_w, oh = work_h;
    compute_target_dimensions(work_w, work_h, opts, ow, oh);
    if (!size_is_possible(ow, oh, opts.format, &res.error)) return res;

    std::vector<std::uint8_t> final_buf;
    if (ow != work_w || oh != work_h) {
        final_buf = resize_rgba(work_rgba, work_w, work_h, ow, oh);
    } else if (opts.add_field_stamp || opts.rotate != RotateMode::None || opts.flip_h || opts.flip_v ||
               opts.grayscale || opts.brightness != 0 || opts.contrast != 0) {
        final_buf.assign(work_rgba, work_rgba + static_cast<std::size_t>(ow) * static_cast<std::size_t>(oh) * 4u);
    }
    if (!final_buf.empty()) {
        apply_pixel_adjustments_rgba(final_buf, ow, oh, opts);
    }
    if (opts.add_field_stamp && !final_buf.empty()) {
        std::string label = opts.stamp_text;
        if (label.empty()) {
            const std::time_t now = std::time(nullptr);
            std::tm tm_b{};
#ifdef _WIN32
            localtime_s(&tm_b, &now);
#else
            localtime_r(&now, &tm_b);
#endif
            char db[32];
            std::snprintf(db, sizeof(db), "%04d-%02d-%02d", tm_b.tm_year + 1900, tm_b.tm_mon + 1, tm_b.tm_mday);
            label = std::string(db) + " " + hb::path_utf8(src.stem());
        }
        stamp_text_bottom_right_rgba(final_buf.data(), ow, oh, label);
    }
    const std::uint8_t* final_rgba = final_buf.empty() ? work_rgba : final_buf.data();

    const std::string out_stem = format_output_stem_ex(opts, hb::path_utf8(src.stem()), ow, oh, opts.seq_index);
    bool should_skip = false;
    res.dst = resolve_output_path(src, out_dir, opts, out_stem, output_format_ext(opts.format), should_skip);
    if (should_skip) {
        res.out_w = ow;
        res.out_h = oh;
        res.ok = true;
        res.skipped = true;
        return res;
    }

    bool ok = false;
    if (opts.format == OutputFormat::Png) {
        ok = hb::write_rgba_png(res.dst, ow, oh, final_rgba);
    } else if (opts.format == OutputFormat::Jpg) {
        if (opts.target_max_bytes > 0) {
            std::vector<std::uint8_t> best_buf;
            std::vector<std::uint8_t> try_buf;
            std::vector<std::uint8_t> scaled_buf;
            int best_q = 15;
            const std::uint8_t* cur_rgba = final_rgba;
            int cur_w = ow, cur_h = oh;

            for (int ds = 0; ds < 4; ++ds) {
                int lo = 15, hi = 95;
                bool found_fit = false;
                for (int step = 0; step < 6; ++step) {
                    const int mid = (lo + hi) / 2;
                    if (!encode_jpg_mem(cur_rgba, cur_w, cur_h, mid, try_buf)) break;
                    if (try_buf.size() <= opts.target_max_bytes) {
                        found_fit = true;
                        best_buf = try_buf;
                        best_q = mid;
                        lo = mid + 1;
                    } else {
                        hi = mid - 1;
                    }
                }
                if (found_fit) {
                    ow = cur_w;
                    oh = cur_h;
                    break;
                }
                // Record smallest attempted encoding at q=15
                if (encode_jpg_mem(cur_rgba, cur_w, cur_h, 15, try_buf)) {
                    best_buf = try_buf;
                    best_q = 15;
                    ow = cur_w;
                    oh = cur_h;
                }
                if (cur_w <= 64 || cur_h <= 64 || ds == 3) break;
                const int nw = std::max(1, static_cast<int>(std::round(cur_w * 0.75f)));
                const int nh = std::max(1, static_cast<int>(std::round(cur_h * 0.75f)));
                scaled_buf = resize_rgba(cur_rgba, cur_w, cur_h, nw, nh);
                cur_rgba = scaled_buf.data();
                cur_w = nw;
                cur_h = nh;
            }

            if (!best_buf.empty()) {
                ok = hb::write_file_atomic(res.dst, {reinterpret_cast<const char*>(best_buf.data()), best_buf.size()});
                res.final_jpg_quality = best_q;
                res.over_target = best_buf.size() > opts.target_max_bytes;
            }
        } else {
            std::string file;
            const int q = std::clamp(opts.jpg_quality, 10, 100);
            ok = stbi_write_jpg_to_func(write_stream_cb, &file, ow, oh, 4, final_rgba, q) != 0 &&
                 hb::write_file_atomic(res.dst, file);
            res.final_jpg_quality = q;
        }
    } else {
        std::string file;
        ok = stbi_write_bmp_to_func(write_stream_cb, &file, ow, oh, 4, final_rgba) != 0 &&
             hb::write_file_atomic(res.dst, file);
    }

    res.out_w = ow;
    res.out_h = oh;
    if (!ok) {
        res.error = "Failed writing output image.";
        return res;
    }

    if (have_mtime) {
        ec.clear();
        std::filesystem::last_write_time(res.dst, src_mtime, ec);
    }

    ec.clear();
    res.bytes_after = std::filesystem::file_size(res.dst, ec);
    res.ok = true;
    return res;
}

ConvertItemResult convert_image(const std::filesystem::path& src,
                                const std::filesystem::path& out_dir,
                                const ConvertOptions& opts) {
    try {
        return convert_one(src, out_dir, opts);
    } catch (const std::bad_alloc&) { // one huge picture must not end the whole batch
        ConvertItemResult res{};
        res.src = src;
        res.error = "Not enough memory for a picture this large.";
        return res;
    }
}

static bool prepare_oriented_rgba(const std::filesystem::path& src,
                                  const ConvertOptions& opts,
                                  OutputFormat format,
                                  int& ow,
                                  int& oh,
                                  std::vector<std::uint8_t>& out_rgba) {
    out_rgba.clear();
    std::ifstream in(src, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamsize raw_sz = in.tellg();
    if (raw_sz <= 0) return false;
    in.seekg(0, std::ios::beg);
    std::vector<unsigned char> raw(static_cast<std::size_t>(raw_sz));
    if (!in.read(reinterpret_cast<char*>(raw.data()), raw_sz)) return false;

    int w = 0, h = 0, ch = 0;
    const Pixels hold(raw.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ? nullptr
                          : stbi_load_from_memory(raw.data(), static_cast<int>(raw.size()), &w, &h, &ch, 4));
    unsigned char* pixels = hold.get();
    if (!pixels || w <= 0 || h <= 0) return false;
    if (format != OutputFormat::Png) put_on_white(pixels, w, h);

    std::vector<std::uint8_t> oriented;
    const std::uint8_t* work = pixels;
    int ww = w, wh = h;
    const int orient = opts.auto_orient ? read_jpeg_exif_orientation(raw.data(), raw.size()) : 1;
    if (orient >= 2 && orient <= 8) {
        int nw = w, nh = h;
        oriented = apply_exif_orientation_rgba(pixels, w, h, orient, nw, nh);
        if (!oriented.empty()) { work = oriented.data(); ww = nw; wh = nh; }
    }

    ow = ww; oh = wh;
    compute_target_dimensions(ww, wh, opts, ow, oh);
    if (!size_is_possible(ow, oh, format, nullptr)) return false;
    if (ow != ww || oh != wh) {
        out_rgba = resize_rgba(work, ww, wh, ow, oh);
    } else {
        out_rgba.assign(work, work + static_cast<std::size_t>(ww) * static_cast<std::size_t>(wh) * 4u);
    }
    apply_pixel_adjustments_rgba(out_rgba, ow, oh, opts);
    if (opts.add_field_stamp) {
        std::string label = opts.stamp_text;
        if (label.empty()) {
            const std::time_t now = std::time(nullptr);
            std::tm tm_b{};
#ifdef _WIN32
            localtime_s(&tm_b, &now);
#else
            localtime_r(&now, &tm_b);
#endif
            char db[32];
            std::snprintf(db, sizeof(db), "%04d-%02d-%02d", tm_b.tm_year + 1900, tm_b.tm_mon + 1, tm_b.tm_mday);
            label = std::string(db) + " " + hb::path_utf8(src.stem());
        }
        stamp_text_bottom_right_rgba(out_rgba.data(), ow, oh, label);
    }
    return true;
}

static bool estimate(const std::filesystem::path& src,
                     const ConvertOptions& opts,
                     int max_thumb_dim,
                     std::uint64_t& out_bytes_before,
                     std::uint64_t& out_bytes_after,
                     int& out_w,
                     int& out_h,
                     int& thumb_w,
                     int& thumb_h,
                     std::vector<std::uint8_t>& thumb_rgba) {
    out_bytes_before = out_bytes_after = 0;
    out_w = out_h = thumb_w = thumb_h = 0;
    thumb_rgba.clear();
    std::error_code ec;
    out_bytes_before = std::filesystem::file_size(src, ec);
    if (ec) return false;

    std::vector<std::uint8_t> work;
    if (!prepare_oriented_rgba(src, opts, opts.format, out_w, out_h, work)) return false;

    std::vector<std::uint8_t> encoded;
    if (opts.format == OutputFormat::Jpg) {
        const int q = (opts.target_max_bytes > 0) ? 78 : std::clamp(opts.jpg_quality, 10, 100);
        if (!encode_jpg_mem(work.data(), out_w, out_h, q, encoded)) return false;
        if (opts.target_max_bytes > 0 && encoded.size() > opts.target_max_bytes) {
            int lo = 15, hi = 90;
            for (int i = 0; i < 6; ++i) {
                const int mid = (lo + hi) / 2;
                std::vector<std::uint8_t> trial;
                if (!encode_jpg_mem(work.data(), out_w, out_h, mid, trial)) break;
                if (trial.size() <= opts.target_max_bytes) { encoded = std::move(trial); lo = mid + 1; }
                else hi = mid - 1;
            }
        }
        out_bytes_after = encoded.size();
        int dw = 0, dh = 0, dc = 0;
        unsigned char* dec = stbi_load_from_memory(encoded.data(), static_cast<int>(encoded.size()), &dw, &dh, &dc, 4);
        if (dec && dw > 0 && dh > 0) {
            const float sc = (max_thumb_dim > 0 && std::max(dw, dh) > max_thumb_dim)
                                 ? static_cast<float>(max_thumb_dim) / static_cast<float>(std::max(dw, dh))
                                 : 1.0f;
            thumb_w = std::max(1, static_cast<int>(std::round(dw * sc)));
            thumb_h = std::max(1, static_cast<int>(std::round(dh * sc)));
            thumb_rgba = (thumb_w != dw || thumb_h != dh)
                             ? resize_rgba(dec, dw, dh, thumb_w, thumb_h)
                             : std::vector<std::uint8_t>(dec, dec + static_cast<std::size_t>(dw) * dh * 4u);
            stbi_image_free(dec);
            return true;
        }
    } else if (opts.format == OutputFormat::Png) {
        stbi_write_png_to_func(write_vec_cb, &encoded, out_w, out_h, 4, work.data(), out_w * 4);
        out_bytes_after = encoded.size();
    } else {
        stbi_write_bmp_to_func(write_vec_cb, &encoded, out_w, out_h, 4, work.data());
        out_bytes_after = encoded.size();
    }

    const float sc = (max_thumb_dim > 0 && std::max(out_w, out_h) > max_thumb_dim)
                         ? static_cast<float>(max_thumb_dim) / static_cast<float>(std::max(out_w, out_h))
                         : 1.0f;
    thumb_w = std::max(1, static_cast<int>(std::round(out_w * sc)));
    thumb_h = std::max(1, static_cast<int>(std::round(out_h * sc)));
    thumb_rgba = (thumb_w != out_w || thumb_h != out_h)
                     ? resize_rgba(work.data(), out_w, out_h, thumb_w, thumb_h)
                     : work;
    return true;
}

bool estimate_converted_image(const std::filesystem::path& src,
                              const ConvertOptions& opts,
                              int max_thumb_dim,
                              std::uint64_t& out_bytes_before,
                              std::uint64_t& out_bytes_after,
                              int& out_w,
                              int& out_h,
                              int& thumb_w,
                              int& thumb_h,
                              std::vector<std::uint8_t>& thumb_rgba) {
    try {
        return estimate(src, opts, max_thumb_dim, out_bytes_before, out_bytes_after, out_w, out_h, thumb_w, thumb_h, thumb_rgba);
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool combine_images_to_pdf(const std::vector<std::filesystem::path>& images,
                           const ConvertOptions& opts,
                           const std::filesystem::path& out_pdf,
                           std::string* error_out,
                           std::vector<std::filesystem::path>* left_out,
                           const std::atomic<bool>* cancel) try {
    if (images.empty()) {
        if (error_out) *error_out = "No images provided.";
        return false;
    }

    struct PdfPageImg {
        int w = 0;
        int h = 0;
        std::vector<std::uint8_t> jpeg;
    };
    std::vector<PdfPageImg> pages;
    pages.reserve(images.size());
    const int q = std::clamp(opts.jpg_quality, 30, 95);
    for (const auto& img_path : images) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            if (error_out) *error_out = "Cancelled.";
            return false;
        }
        std::vector<std::uint8_t> rgba;
        int pw = 0, ph = 0;
        std::vector<std::uint8_t> jpg;
        if (!prepare_oriented_rgba(img_path, opts, OutputFormat::Jpg, pw, ph, rgba) || !encode_jpg_mem(rgba.data(), pw, ph, q, jpg)) {
            if (left_out != nullptr) left_out->push_back(img_path);
            continue;
        }
        pages.push_back(PdfPageImg{pw, ph, std::move(jpg)});
    }
    if (pages.empty()) {
        if (error_out) *error_out = "Failed to decode/encode any source images.";
        return false;
    }

    std::ostringstream out(std::ios::binary);

    std::vector<std::uint64_t> offsets;
    offsets.push_back(0); // obj 0 dummy
    auto write_str = [&](std::string_view s) { out.write(s.data(), static_cast<std::streamsize>(s.size())); };
    auto begin_obj = [&](int id) {
        offsets.resize(std::max<std::size_t>(offsets.size(), static_cast<std::size_t>(id) + 1));
        offsets[static_cast<std::size_t>(id)] = static_cast<std::uint64_t>(out.tellp());
        write_str(std::to_string(id) + " 0 obj\n");
    };

    write_str("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n");
    // obj 1: Catalog, obj 2: Pages, then per page: [img, content, page]
    begin_obj(1);
    write_str("<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");

    std::string kids;
    for (std::size_t i = 0; i < pages.size(); ++i) {
        if (i > 0) kids.push_back(' ');
        kids += std::to_string(3 + i * 3 + 2) + " 0 R";
    }
    begin_obj(2);
    write_str("<< /Type /Pages /Kids [ " + kids + " ] /Count " + std::to_string(pages.size()) + " >>\nendobj\n");

    for (std::size_t i = 0; i < pages.size(); ++i) {
        const auto& pg = pages[i];
        const int img_id = static_cast<int>(3 + i * 3);
        const int cnt_id = img_id + 1;
        const int pg_id = img_id + 2;

        // Fit image onto Letter page (612x792) with 18pt margin, rotating to landscape when wider than tall
        const bool landscape = pg.w > pg.h;
        const double sheet_w = landscape ? 792.0 : 612.0;
        const double sheet_h = landscape ? 612.0 : 792.0;
        const double margin = 18.0;
        const double scale = std::min((sheet_w - margin * 2.0) / pg.w, (sheet_h - margin * 2.0) / pg.h);
        const double dw = pg.w * scale;
        const double dh = pg.h * scale;
        const double dx = (sheet_w - dw) * 0.5;
        const double dy = (sheet_h - dh) * 0.5;

        begin_obj(img_id);
        char img_hdr[256];
        std::snprintf(img_hdr, sizeof(img_hdr),
                      "<< /Type /XObject /Subtype /Image /Width %d /Height %d "
                      "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length %zu >>\nstream\n",
                      pg.w, pg.h, pg.jpeg.size());
        write_str(img_hdr);
        out.write(reinterpret_cast<const char*>(pg.jpeg.data()), static_cast<std::streamsize>(pg.jpeg.size()));
        write_str("\nendstream\nendobj\n");

        char stream_body[160];
        std::snprintf(stream_body, sizeof(stream_body), "q %.2f 0 0 %.2f %.2f %.2f cm /Im0 Do Q\n", dw, dh, dx, dy);
        const std::string sb(stream_body);
        begin_obj(cnt_id);
        write_str("<< /Length " + std::to_string(sb.size()) + " >>\nstream\n" + sb + "endstream\nendobj\n");

        begin_obj(pg_id);
        char pg_dict[256];
        std::snprintf(pg_dict, sizeof(pg_dict),
                      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %.2f %.2f] "
                      "/Resources << /XObject << /Im0 %d 0 R >> >> /Contents %d 0 R >>\nendobj\n",
                      sheet_w, sheet_h, img_id, cnt_id);
        write_str(pg_dict);
    }

    const std::uint64_t xref_pos = static_cast<std::uint64_t>(out.tellp());
    write_str("xref\n0 " + std::to_string(offsets.size()) + "\n");
    write_str("0000000000 65535 f \n");
    for (std::size_t i = 1; i < offsets.size(); ++i) {
        char entry[32];
        std::snprintf(entry, sizeof(entry), "%010llu 00000 n \n", static_cast<unsigned long long>(offsets[i]));
        write_str(entry);
    }
    write_str("trailer\n<< /Size " + std::to_string(offsets.size()) + " /Root 1 0 R >>\nstartxref\n" +
              std::to_string(xref_pos) + "\n%%EOF\n");
    return static_cast<bool>(out) && hb::write_file_atomic(out_pdf, out.view(), error_out);
} catch (const std::bad_alloc&) {
    if (error_out) *error_out = "Not enough memory for these pictures.";
    return false;
}

} // namespace hb::convert
