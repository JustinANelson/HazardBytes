#pragma once

// Zoom and fit arithmetic for the page canvas. Pan is the page's top-left corner in canvas pixels.

#include <algorithm>
#include <cmath>

namespace hb::pdf {

inline constexpr float kMinZoom = 0.05f;
inline constexpr float kMaxZoom = 32.0f;
inline constexpr float kFitMargin = 14.0f;

enum class FitMode { None, Page, Width };

struct ViewState {
    float zoom = 1.0f;
    float pan_x = 0.0f;
    float pan_y = 0.0f;
};

inline float clamp_zoom(float z) { return std::clamp(z, kMinZoom, kMaxZoom); }

// Page and canvas sizes must be positive.
inline ViewState fit_page(float page_w, float page_h, float canvas_w, float canvas_h) {
    ViewState v;
    v.zoom = clamp_zoom(std::min((canvas_w - 2 * kFitMargin) / page_w, (canvas_h - 2 * kFitMargin) / page_h));
    v.pan_x = (canvas_w - page_w * v.zoom) * 0.5f;
    v.pan_y = (canvas_h - page_h * v.zoom) * 0.5f;
    return v;
}

// Fills the canvas width and shows the top of the page.
inline ViewState fit_width(float page_w, float page_h, float canvas_w, float canvas_h) {
    ViewState v;
    v.zoom = clamp_zoom((canvas_w - 2 * kFitMargin) / page_w);
    v.pan_x = (canvas_w - page_w * v.zoom) * 0.5f;
    v.pan_y = std::max(kFitMargin, (canvas_h - page_h * v.zoom) * 0.5f);
    return v;
}

// Changes zoom while keeping the page point under canvas position (x, y) where it is.
inline ViewState zoom_about(const ViewState& v, float new_zoom, float x, float y) {
    const float z = clamp_zoom(new_zoom);
    const float ratio = z / v.zoom;
    return ViewState{z, x - (x - v.pan_x) * ratio, y - (y - v.pan_y) * ratio};
}

// Fills the canvas with the rectangle between two canvas positions.
inline ViewState zoom_to_area(const ViewState& v, float x0, float y0, float x1, float y1,
                              float canvas_w, float canvas_h) {
    const float w = std::max(1.0f, std::fabs(x1 - x0)), h = std::max(1.0f, std::fabs(y1 - y0));
    const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
    ViewState out = zoom_about(v, v.zoom * std::min(canvas_w / w, canvas_h / h), cx, cy);
    out.pan_x += canvas_w * 0.5f - cx;
    out.pan_y += canvas_h * 0.5f - cy;
    return out;
}

// Keeps a strip of the page on the canvas so it cannot be lost.
inline ViewState keep_visible(ViewState v, float page_w, float page_h, float canvas_w, float canvas_h) {
    constexpr float kStrip = 40.0f;
    v.pan_x = std::clamp(v.pan_x, std::min(kStrip - page_w * v.zoom, canvas_w - kStrip), canvas_w - kStrip);
    v.pan_y = std::clamp(v.pan_y, std::min(kStrip - page_h * v.zoom, canvas_h - kStrip), canvas_h - kStrip);
    return v;
}

// Moves the page so none of the canvas is left empty that the page could fill.
inline ViewState settle_on_page(ViewState v, float page_w, float page_h, float canvas_w, float canvas_h) {
    auto along = [](float pan, float size, float canvas) {
        if (size <= canvas - 2 * kFitMargin) return (canvas - size) * 0.5f;
        return std::clamp(pan, canvas - size - kFitMargin, kFitMargin);
    };
    v.pan_x = along(v.pan_x, page_w * v.zoom, canvas_w);
    v.pan_y = along(v.pan_y, page_h * v.zoom, canvas_h);
    return v;
}

// Scrolls down (positive) or up by `distance` pixels, stopping at the page's edge. Returns 0 if the
// page moved, or +1 / -1 when it was already at that edge and the next / previous page is wanted.
inline int scroll_page(ViewState& v, float distance, float page_h, float canvas_h) {
    const float height = page_h * v.zoom;
    if (distance == 0.0f) return 0;
    const int step = distance > 0.0f ? 1 : -1;
    if (height <= canvas_h - 2 * kFitMargin + 1.0f) return step; // all of it is showing
    const float bottom = canvas_h - height - kFitMargin;
    if (step > 0) {
        if (v.pan_y <= bottom + 0.5f) return step;
        v.pan_y = std::max(bottom, v.pan_y - distance);
    } else {
        if (v.pan_y >= kFitMargin - 0.5f) return step;
        v.pan_y = std::min(kFitMargin, v.pan_y - distance);
    }
    return 0;
}

// Where a page starts after scrolling onto it: its top going forward, its bottom going back.
inline float landing_pan_y(float zoom, int step, float page_h, float canvas_h) {
    const float height = page_h * zoom;
    if (height <= canvas_h - 2 * kFitMargin + 1.0f) return (canvas_h - height) * 0.5f;
    return step > 0 ? kFitMargin : canvas_h - height - kFitMargin;
}

} // namespace hb::pdf
