#include "hb/pdf/render_queue.hpp"

#include <algorithm>
#include <utility>

namespace hb::pdf {

RenderQueue::RenderQueue(std::function<void()> on_done) : on_done_(std::move(on_done)) {}

PageBitmap RenderQueue::draw(RenderSlot slot, const RenderJob& job) {
    if (job.w > 0) return job.doc->render_region(job.page, job.zoom, job.rotation, job.x, job.y, job.w, job.h);
    const bool passing = slot == RenderSlot::Thumb; // thumbnails shouldn't push out the sheets in use
    auto bitmap = job.doc->render_page(job.page, job.zoom, job.rotation, !passing);
    if (job.other == nullptr) return bitmap;
    return compute_visual_diff(bitmap, job.other->render_page(job.other_page, job.zoom, job.rotation));
}

void RenderQueue::request(RenderSlot slot, const RenderJob& job) {
    if (job.doc == nullptr) return;
    if (immediate_) {
        done_.push_back({slot, job, draw(slot, job)});
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& waiting = waiting_[static_cast<std::size_t>(slot)];
        const bool on_its_way = (running_ && running_->first == slot && running_->second == job) ||
                                std::any_of(done_.begin(), done_.end(), [&](const Done& d) { return d.slot == slot && d.job == job; });
        if (on_its_way) {
            waiting.reset();
            return;
        }
        if (waiting == job) return;
        waiting = job;
        if (!thread_.joinable()) {
            quit_ = false;
            thread_ = std::thread([this] { run(); });
        }
    }
    wake_.notify_one();
}

void RenderQueue::cancel(RenderSlot slot) {
    std::lock_guard<std::mutex> lock(mutex_);
    waiting_[static_cast<std::size_t>(slot)].reset();
}

std::vector<RenderQueue::Done> RenderQueue::take() {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::exchange(done_, {});
}

void RenderQueue::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++generation_;
    waiting_ = {};
    running_.reset();
    done_.clear();
}

void RenderQueue::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        quit_ = true;
        waiting_ = {};
    }
    wake_.notify_one();
    if (thread_.joinable()) thread_.join();
}

void RenderQueue::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (true) {
        auto next = waiting_.end();
        wake_.wait(lock, [&] {
            next = std::find_if(waiting_.begin(), waiting_.end(), [](const auto& w) { return w.has_value(); });
            return quit_ || next != waiting_.end();
        });
        if (quit_) return;
        const auto slot = static_cast<RenderSlot>(next - waiting_.begin());
        const RenderJob job = **next;
        next->reset();
        running_ = std::pair{slot, job};
        const auto generation = generation_;
        lock.unlock();
        auto bitmap = draw(slot, job);
        lock.lock();
        if (generation != generation_) continue;
        running_.reset();
        done_.push_back({slot, job, std::move(bitmap)});
        lock.unlock();
        if (on_done_) on_done_();
        lock.lock();
    }
}

} // namespace hb::pdf
