#include "hb/capture/capture.hpp"
#include "hb/image_io.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace hb::capture {
namespace {

inline void unpack_rgba(std::uint32_t c, std::uint8_t& r, std::uint8_t& g, std::uint8_t& b, std::uint8_t& a) {
    r = static_cast<std::uint8_t>((c >> 24) & 0xFFu);
    g = static_cast<std::uint8_t>((c >> 16) & 0xFFu);
    b = static_cast<std::uint8_t>((c >> 8) & 0xFFu);
    a = static_cast<std::uint8_t>(c & 0xFFu);
}

inline void blend_px(CaptureImage& img, int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    if (x < 0 || y < 0 || x >= img.width || y >= img.height || a == 0) return;
    std::uint8_t* p = img.rgba.data() + (static_cast<std::size_t>(y) * img.width + x) * 4u;
    if (a == 255) {
        p[0] = r; p[1] = g; p[2] = b; p[3] = 255;
        return;
    }
    const int inv = 255 - a;
    p[0] = static_cast<std::uint8_t>((r * a + p[0] * inv) / 255);
    p[1] = static_cast<std::uint8_t>((g * a + p[1] * inv) / 255);
    p[2] = static_cast<std::uint8_t>((b * a + p[2] * inv) / 255);
    p[3] = 255;
}

void draw_filled_circle(CaptureImage& img, float cx, float cy, float rad, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - rad - 1.0f)));
    const int x1 = std::min(img.width - 1, static_cast<int>(std::ceil(cx + rad + 1.0f)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - rad - 1.0f)));
    const int y1 = std::min(img.height - 1, static_cast<int>(std::ceil(cy + rad + 1.0f)));
    const float r2 = rad * rad;
    for (int y = y0; y <= y1; ++y) {
        const float dy = static_cast<float>(y) - cy;
        for (int x = x0; x <= x1; ++x) {
            const float dx = static_cast<float>(x) - cx;
            if (dx * dx + dy * dy <= r2) blend_px(img, x, y, r, g, b, a);
        }
    }
}

void draw_thick_line(CaptureImage& img, float x0, float y0, float x1, float y1, float thick,
                     std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    const float dist = std::hypot(x1 - x0, y1 - y0);
    const int steps = std::max(1, static_cast<int>(std::ceil(dist)));
    const float rad = std::max(0.75f, thick * 0.5f);
    for (int i = 0; i <= steps; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(steps);
        draw_filled_circle(img, x0 + (x1 - x0) * t, y0 + (y1 - y0) * t, rad, r, g, b, a);
    }
}

void draw_filled_triangle(CaptureImage& img, float x0, float y0, float x1, float y1, float x2, float y2,
                          std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    const int minx = std::max(0, static_cast<int>(std::floor(std::min({x0, x1, x2}))));
    const int maxx = std::min(img.width - 1, static_cast<int>(std::ceil(std::max({x0, x1, x2}))));
    const int miny = std::max(0, static_cast<int>(std::floor(std::min({y0, y1, y2}))));
    const int maxy = std::min(img.height - 1, static_cast<int>(std::ceil(std::max({y0, y1, y2}))));
    auto edge = [](float ax, float ay, float bx, float by, float px, float py) {
        return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
    };
    const float area = edge(x0, y0, x1, y1, x2, y2);
    if (std::fabs(area) < 0.001f) return;
    for (int y = miny; y <= maxy; ++y) {
        for (int x = minx; x <= maxx; ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float py = static_cast<float>(y) + 0.5f;
            const float e0 = edge(x0, y0, x1, y1, px, py);
            const float e1 = edge(x1, y1, x2, y2, px, py);
            const float e2 = edge(x2, y2, x0, y0, px, py);
            if ((area > 0 && e0 >= 0 && e1 >= 0 && e2 >= 0) ||
                (area < 0 && e0 <= 0 && e1 <= 0 && e2 <= 0)) {
                blend_px(img, x, y, r, g, b, a);
            }
        }
    }
}

std::uint8_t glyph_row_5x7(char c, int r) {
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
        case '!': { static constexpr std::uint8_t g[7]={0x04,0x04,0x04,0x04,0x04,0x00,0x04}; return g[r]; }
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

void draw_bitmap_text(CaptureImage& img, int x0, int y0, const std::string& text, int scale,
                      std::uint8_t r, std::uint8_t g, std::uint8_t b, bool with_plate) {
    if (text.empty()) return;
    scale = std::clamp(scale, 1, 5);
    const int pad = 4 * scale;
    const int tw = static_cast<int>(text.size()) * 6 * scale;
    const int th = 7 * scale;
    if (with_plate) {
        for (int y = std::max(0, y0 - pad); y < std::min(img.height, y0 + th + pad); ++y) {
            for (int x = std::max(0, x0 - pad); x < std::min(img.width, x0 + tw + pad); ++x) {
                blend_px(img, x, y, 20, 19, 17, 210);
            }
        }
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const int gx = x0 + static_cast<int>(i) * 6 * scale;
        for (int row = 0; row < 7; ++row) {
            const std::uint8_t bits = glyph_row_5x7(text[i], row);
            for (int col = 0; col < 5; ++col) {
                if (((bits >> (4 - col)) & 1u) == 0) continue;
                for (int sy = 0; sy < scale; ++sy) {
                    for (int sx = 0; sx < scale; ++sx) {
                        blend_px(img, gx + col * scale + sx, y0 + row * scale + sy, r, g, b, 255);
                    }
                }
            }
        }
    }
}

void apply_pixelate(CaptureImage& img, int x0, int y0, int x1, int y1, int block) {
    x0 = std::clamp(x0, 0, img.width);
    x1 = std::clamp(x1, 0, img.width);
    y0 = std::clamp(y0, 0, img.height);
    y1 = std::clamp(y1, 0, img.height);
    block = std::max(4, block);
    for (int by = y0; by < y1; by += block) {
        for (int bx = x0; bx < x1; bx += block) {
            const int ex = std::min(x1, bx + block);
            const int ey = std::min(y1, by + block);
            std::uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int y = by; y < ey; ++y) {
                for (int x = bx; x < ex; ++x) {
                    const auto* p = img.rgba.data() + (static_cast<std::size_t>(y) * img.width + x) * 4u;
                    sr += p[0]; sg += p[1]; sb += p[2]; ++cnt;
                }
            }
            if (cnt == 0) continue;
            const auto ar = static_cast<std::uint8_t>(sr / cnt);
            const auto ag = static_cast<std::uint8_t>(sg / cnt);
            const auto ab = static_cast<std::uint8_t>(sb / cnt);
            for (int y = by; y < ey; ++y) {
                for (int x = bx; x < ex; ++x) {
                    auto* p = img.rgba.data() + (static_cast<std::size_t>(y) * img.width + x) * 4u;
                    p[0] = ar; p[1] = ag; p[2] = ab; p[3] = 255;
                }
            }
        }
    }
}

void apply_box_blur(CaptureImage& img, int x0, int y0, int x1, int y1, int rad) {
    x0 = std::clamp(x0, 0, img.width);
    x1 = std::clamp(x1, 0, img.width);
    y0 = std::clamp(y0, 0, img.height);
    y1 = std::clamp(y1, 0, img.height);
    if (x1 <= x0 || y1 <= y0) return;
    rad = std::clamp(rad, 2, 16);
    std::vector<std::uint8_t> tmp = img.rgba;
    for (int pass = 0; pass < 2; ++pass) {
        const auto& src = (pass == 0) ? img.rgba : tmp;
        auto& dst = (pass == 0) ? tmp : img.rgba;
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                std::uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                for (int ky = std::max(y0, y - rad); ky < std::min(y1, y + rad + 1); ++ky) {
                    for (int kx = std::max(x0, x - rad); kx < std::min(x1, x + rad + 1); ++kx) {
                        const auto* p = src.data() + (static_cast<std::size_t>(ky) * img.width + kx) * 4u;
                        sr += p[0]; sg += p[1]; sb += p[2]; ++cnt;
                    }
                }
                auto* d = dst.data() + (static_cast<std::size_t>(y) * img.width + x) * 4u;
                d[0] = static_cast<std::uint8_t>(sr / cnt);
                d[1] = static_cast<std::uint8_t>(sg / cnt);
                d[2] = static_cast<std::uint8_t>(sb / cnt);
                d[3] = 255;
            }
        }
    }
}

} // namespace

CaptureImage capture_virtual_screen() {
    CaptureImage out{};
#ifdef _WIN32
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return out;

    HDC hdc_scr = GetDC(nullptr);
    HDC hdc_mem = CreateCompatibleDC(hdc_scr);
    HBITMAP hbm = CreateCompatibleBitmap(hdc_scr, vw, vh);
    HGDIOBJ old = SelectObject(hdc_mem, hbm);
    BitBlt(hdc_mem, 0, 0, vw, vh, hdc_scr, vx, vy, SRCCOPY | CAPTUREBLT);

    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(BITMAPINFOHEADER);
    bi.biWidth = vw;
    bi.biHeight = -vh; // top-down
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;

    out.width = vw;
    out.height = vh;
    out.rgba.resize(static_cast<std::size_t>(vw) * static_cast<std::size_t>(vh) * 4u);
    GetDIBits(hdc_mem, hbm, 0, static_cast<UINT>(vh), out.rgba.data(),
              reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS);

    // BGRA -> RGBA
    const std::size_t count = static_cast<std::size_t>(vw) * static_cast<std::size_t>(vh);
    for (std::size_t i = 0; i < count; ++i) {
        std::swap(out.rgba[i * 4 + 0], out.rgba[i * 4 + 2]);
        out.rgba[i * 4 + 3] = 255;
    }

    SelectObject(hdc_mem, old);
    DeleteObject(hbm);
    DeleteDC(hdc_mem);
    ReleaseDC(nullptr, hdc_scr);
#endif
    return out;
}

CaptureImage crop_image(const CaptureImage& src, int x, int y, int w, int h) {
    CaptureImage out{};
    if (src.empty()) return out;
    const int x0 = std::clamp(x, 0, src.width - 1);
    const int y0 = std::clamp(y, 0, src.height - 1);
    const int x1 = std::clamp(x + w, x0 + 1, src.width);
    const int y1 = std::clamp(y + h, y0 + 1, src.height);
    out.width = x1 - x0;
    out.height = y1 - y0;
    out.rgba.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4u);
    for (int row = 0; row < out.height; ++row) {
        std::memcpy(out.rgba.data() + static_cast<std::size_t>(row) * out.width * 4u,
                    src.rgba.data() + (static_cast<std::size_t>(y0 + row) * src.width + x0) * 4u,
                    static_cast<std::size_t>(out.width) * 4u);
    }
    return out;
}

bool copy_image_to_clipboard(const CaptureImage& img) {
#ifdef _WIN32
    if (img.empty()) return false;
    const std::size_t pixel_bytes = static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height) * 4u;
    const std::size_t total = sizeof(BITMAPINFOHEADER) + pixel_bytes;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, total);
    if (!hMem) return false;
    auto* ptr = static_cast<std::uint8_t*>(GlobalLock(hMem));
    if (!ptr) { GlobalFree(hMem); return false; }

    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(BITMAPINFOHEADER);
    bi.biWidth = img.width;
    bi.biHeight = -img.height; // top-down
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;
    std::memcpy(ptr, &bi, sizeof(bi));

    auto* dst = ptr + sizeof(bi);
    const std::size_t count = static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height);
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

bool read_image_from_clipboard(CaptureImage& out_img) {
    out_img = {};
#ifdef _WIN32
    if (!IsClipboardFormatAvailable(CF_DIB)) return false;
    if (!OpenClipboard(nullptr)) return false;
    HANDLE h = GetClipboardData(CF_DIB);
    if (!h) { CloseClipboard(); return false; }
    const auto* bi = static_cast<const BITMAPINFOHEADER*>(GlobalLock(h));
    if (!bi || bi->biSize < sizeof(BITMAPINFOHEADER)) {
        if (bi) GlobalUnlock(h);
        CloseClipboard();
        return false;
    }
    const int w = bi->biWidth;
    const bool top_down = bi->biHeight < 0;
    const int abs_h = top_down ? -bi->biHeight : bi->biHeight;
    const int bpp = bi->biBitCount;
    bool ok = false;
    if (w > 0 && abs_h > 0 && w <= 8192 && abs_h <= 8192 &&
        (bi->biCompression == BI_RGB || bi->biCompression == BI_BITFIELDS) &&
        (bpp == 24 || bpp == 32)) {
        std::size_t off = bi->biSize + (bi->biCompression == BI_BITFIELDS ? 12u : 0u);
        const auto* base = reinterpret_cast<const std::uint8_t*>(bi) + off;
        const std::size_t stride = ((static_cast<std::size_t>(w) * bpp + 31u) / 32u) * 4u;
        out_img.width = w;
        out_img.height = abs_h;
        out_img.rgba.resize(static_cast<std::size_t>(w) * abs_h * 4u);
        for (int y = 0; y < abs_h; ++y) {
            const int sy = top_down ? y : (abs_h - 1 - y);
            const auto* src = base + static_cast<std::size_t>(sy) * stride;
            auto* dst = out_img.rgba.data() + static_cast<std::size_t>(y) * w * 4u;
            for (int x = 0; x < w; ++x) {
                const int s = (bpp == 32) ? 4 : 3;
                dst[x * 4 + 0] = src[x * s + 2];
                dst[x * 4 + 1] = src[x * s + 1];
                dst[x * 4 + 2] = src[x * s + 0];
                dst[x * 4 + 3] = 255;
            }
        }
        ok = true;
    }
    GlobalUnlock(h);
    CloseClipboard();
    return ok;
#else
    return false;
#endif
}

void move_annotations(std::vector<Annotation>& annots, float dx, float dy) {
    for (auto& a : annots) {
        a.x0 += dx;
        a.x1 += dx;
        a.y0 += dy;
        a.y1 += dy;
    }
}

CaptureImage flatten_annotations(const CaptureImage& base, const std::vector<Annotation>& annots) {
    CaptureImage out = base;
    if (out.empty()) return out;

    for (const auto& a : annots) {
        std::uint8_t r = 0, g = 0, b = 0, al = 255;
        unpack_rgba(a.color_rgba, r, g, b, al);
        const int x0 = static_cast<int>(std::round(std::min(a.x0, a.x1)));
        const int y0 = static_cast<int>(std::round(std::min(a.y0, a.y1)));
        const int x1 = static_cast<int>(std::round(std::max(a.x0, a.x1)));
        const int y1 = static_cast<int>(std::round(std::max(a.y0, a.y1)));

        switch (a.kind) {
            case AnnotKind::Pixelate:
                apply_pixelate(out, x0, y0, x1, y1, std::max(8, static_cast<int>(a.stroke_width * 4.0f)));
                break;
            case AnnotKind::Blur:
                apply_box_blur(out, x0, y0, x1, y1, std::max(4, static_cast<int>(a.stroke_width * 2.5f)));
                break;
            case AnnotKind::Highlight:
                for (int y = std::max(0, y0); y < std::min(out.height, y1); ++y) {
                    for (int x = std::max(0, x0); x < std::min(out.width, x1); ++x) {
                        blend_px(out, x, y, r, g, b, 85);
                    }
                }
                break;
            case AnnotKind::Box: {
                const float sw = std::max(1.5f, a.stroke_width);
                draw_thick_line(out, x0, y0, x1, y0, sw, r, g, b, 255);
                draw_thick_line(out, x1, y0, x1, y1, sw, r, g, b, 255);
                draw_thick_line(out, x1, y1, x0, y1, sw, r, g, b, 255);
                draw_thick_line(out, x0, y1, x0, y0, sw, r, g, b, 255);
                break;
            }
            case AnnotKind::Arrow: {
                const float sw = std::max(2.0f, a.stroke_width);
                const float dx = a.x1 - a.x0, dy = a.y1 - a.y0;
                const float len = std::hypot(dx, dy);
                draw_thick_line(out, a.x0, a.y0, a.x1, a.y1, sw, r, g, b, 255);
                if (len > 4.0f) {
                    const float ux = dx / len, uy = dy / len;
                    const float head = std::max(12.0f, sw * 4.5f), wing = head * 0.55f;
                    const float bx = a.x1 - ux * head, by = a.y1 - uy * head;
                    draw_filled_triangle(out, a.x1, a.y1,
                                         bx - uy * wing, by + ux * wing,
                                         bx + uy * wing, by - ux * wing, r, g, b, 255);
                }
                break;
            }
            case AnnotKind::StepPin: {
                const float rad = std::max(13.0f, a.stroke_width * 4.0f);
                draw_filled_circle(out, a.x0, a.y0, rad + 1.5f, 255, 255, 255, 240);
                draw_filled_circle(out, a.x0, a.y0, rad, r, g, b, 255);
                const std::string num = std::to_string(a.step_num);
                const int sc = 2;
                const int tw = static_cast<int>(num.size()) * 6 * sc - sc;
                draw_bitmap_text(out, static_cast<int>(a.x0) - tw / 2,
                                 static_cast<int>(a.y0) - (7 * sc) / 2, num, sc, 255, 255, 255, false);
                break;
            }
            case AnnotKind::Text:
                draw_bitmap_text(out, static_cast<int>(a.x0), static_cast<int>(a.y0), a.text, 2, r, g, b, true);
                break;
        }
    }
    return out;
}

bool save_capture_png(const CaptureImage& base,
                      const std::vector<Annotation>& annots,
                      const std::filesystem::path& out_path) {
    const CaptureImage flat = flatten_annotations(base, annots);
    if (flat.empty()) return false;
    return hb::write_rgba_png(out_path, flat.width, flat.height, flat.rgba.data());
}

} // namespace hb::capture
