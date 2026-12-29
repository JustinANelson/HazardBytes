#include "hb/convert/converter.hpp"
#include "hb/image_io.hpp"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_image_write.h" // implementation lives in hb_common/src/image_io.cpp

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <vector>

namespace hb::convert {
namespace {

void write_stream_cb(void* ctx, void* data, int size) {
    auto* out = static_cast<std::ofstream*>(ctx);
    if (out != nullptr && data != nullptr && size > 0) {
        out->write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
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

std::vector<std::uint8_t> resize_bilinear_rgba(const std::uint8_t* src, int sw, int sh, int dw, int dh) {
    std::vector<std::uint8_t> dst(static_cast<std::size_t>(dw) * static_cast<std::size_t>(dh) * 4u);
    const float sx_ratio = static_cast<float>(sw) / static_cast<float>(dw);
    const float sy_ratio = static_cast<float>(sh) / static_cast<float>(dh);

    for (int y = 0; y < dh; ++y) {
        const float sy = std::clamp((static_cast<float>(y) + 0.5f) * sy_ratio - 0.5f, 0.0f, static_cast<float>(sh - 1));
        const int y0 = static_cast<int>(std::floor(sy));
        const int y1 = std::min(y0 + 1, sh - 1);
        const float fy = sy - static_cast<float>(y0);

        for (int x = 0; x < dw; ++x) {
            const float sx = std::clamp((static_cast<float>(x) + 0.5f) * sx_ratio - 0.5f, 0.0f, static_cast<float>(sw - 1));
            const int x0 = static_cast<int>(std::floor(sx));
            const int x1 = std::min(x0 + 1, sw - 1);
            const float fx = sx - static_cast<float>(x0);

            const std::uint8_t* p00 = src + (static_cast<std::size_t>(y0) * sw + x0) * 4u;
            const std::uint8_t* p10 = src + (static_cast<std::size_t>(y0) * sw + x1) * 4u;
            const std::uint8_t* p01 = src + (static_cast<std::size_t>(y1) * sw + x0) * 4u;
            const std::uint8_t* p11 = src + (static_cast<std::size_t>(y1) * sw + x1) * 4u;

            std::uint8_t* dp = dst.data() + (static_cast<std::size_t>(y) * dw + x) * 4u;
            for (int c = 0; c < 4; ++c) {
                const float top = p00[c] * (1.0f - fx) + p10[c] * fx;
                const float bot = p01[c] * (1.0f - fx) + p11[c] * fx;
                dp[c] = static_cast<std::uint8_t>(std::clamp(top * (1.0f - fy) + bot * fy + 0.5f, 0.0f, 255.0f));
            }
        }
    }
    return dst;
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

ConvertItemResult convert_image(const std::filesystem::path& src,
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
    unsigned char* pixels = stbi_load_from_memory(raw.data(), static_cast<int>(raw.size()), &w, &h, &ch, 4);
    if (pixels == nullptr || w <= 0 || h <= 0) {
        res.error = "Unsupported or corrupted image file.";
        return res;
    }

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
    if (opts.max_dimension > 0 && std::max(work_w, work_h) > opts.max_dimension) {
        const float scale = static_cast<float>(opts.max_dimension) / static_cast<float>(std::max(work_w, work_h));
        ow = std::max(1, static_cast<int>(std::round(work_w * scale)));
        oh = std::max(1, static_cast<int>(std::round(work_h * scale)));
    }

    std::vector<std::uint8_t> resized;
    const std::uint8_t* final_rgba = work_rgba;
    if (ow != work_w || oh != work_h) {
        resized = resize_bilinear_rgba(work_rgba, work_w, work_h, ow, oh);
        final_rgba = resized.data();
    }

    const std::filesystem::path target_dir = out_dir.empty() ? src.parent_path() : out_dir;
    std::filesystem::create_directories(target_dir, ec);
    res.dst = target_dir / (src.stem().string() + "_hb" + output_format_ext(opts.format));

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
                scaled_buf = resize_bilinear_rgba(cur_rgba, cur_w, cur_h, nw, nh);
                cur_rgba = scaled_buf.data();
                cur_w = nw;
                cur_h = nh;
            }

            if (!best_buf.empty()) {
                std::ofstream out(res.dst, std::ios::binary | std::ios::trunc);
                if (out) {
                    out.write(reinterpret_cast<const char*>(best_buf.data()),
                              static_cast<std::streamsize>(best_buf.size()));
                    out.flush();
                    ok = static_cast<bool>(out);
                    res.final_jpg_quality = best_q;
                }
            }
        } else {
            std::ofstream out(res.dst, std::ios::binary | std::ios::trunc);
            if (out) {
                const int q = std::clamp(opts.jpg_quality, 10, 100);
                ok = stbi_write_jpg_to_func(write_stream_cb, &out, ow, oh, 4, final_rgba, q) != 0;
                out.flush();
                ok = ok && static_cast<bool>(out);
                res.final_jpg_quality = q;
            }
        }
    } else {
        std::ofstream out(res.dst, std::ios::binary | std::ios::trunc);
        if (out) {
            ok = stbi_write_bmp_to_func(write_stream_cb, &out, ow, oh, 4, final_rgba) != 0;
            out.flush();
            ok = ok && static_cast<bool>(out);
        }
    }

    res.out_w = ow;
    res.out_h = oh;
    stbi_image_free(pixels);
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

} // namespace hb::convert
