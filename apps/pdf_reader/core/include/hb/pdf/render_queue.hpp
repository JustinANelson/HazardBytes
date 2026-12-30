#pragma once

#include "hb/pdf/document.hpp"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace hb::pdf {

// What a drawing is for, most urgent first.
enum class RenderSlot { Sharp, LeftSharp, Page, LeftPage, Diff, Thumb, Ahead, Count };

struct RenderJob {
    const PdfDocument* doc = nullptr;
    int page = -1;
    int rotation = 0;
    float zoom = 1.0f;
    int x = 0, y = 0, w = 0, h = 0;     // part of the page, as in render_region(); w = 0: the whole page
    const PdfDocument* other = nullptr; // Diff: compare with this page
    int other_page = -1;

    bool operator==(const RenderJob&) const = default;
};

// Draws sheets on one background thread so the window never waits for them. Each slot holds only the
// latest wish: asking again replaces a job that has not started, so nothing outdated piles up.
class RenderQueue {
public:
    struct Done {
        RenderSlot slot;
        RenderJob job;
        PageBitmap bitmap;
    };

    explicit RenderQueue(std::function<void()> on_done = {});
    ~RenderQueue() { stop(); }
    RenderQueue(const RenderQueue&) = delete;
    RenderQueue& operator=(const RenderQueue&) = delete;

    void request(RenderSlot slot, const RenderJob& job);
    void cancel(RenderSlot slot);
    std::vector<Done> take();
    void reset();                   // forgets all jobs and results, including one being drawn now
    void stop();                    // waits for the thread; call before the documents go away
    void set_immediate(bool on) { immediate_ = on; } // draw inside request(), for screenshots

private:
    static PageBitmap draw(RenderSlot slot, const RenderJob& job);
    void run();

    std::function<void()> on_done_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::array<std::optional<RenderJob>, static_cast<std::size_t>(RenderSlot::Count)> waiting_;
    std::optional<std::pair<RenderSlot, RenderJob>> running_;
    std::vector<Done> done_;
    std::uint64_t generation_ = 0;
    bool quit_ = false;
    bool immediate_ = false;
    std::thread thread_;
};

} // namespace hb::pdf
