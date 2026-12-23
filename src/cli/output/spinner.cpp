#include "output/spinner.h"
#include "cli/console.h"

#include <array>
#include <chrono>

namespace mint {

WaitSpinner::~WaitSpinner() { stop(); }

void WaitSpinner::start(std::string label) {
    stop();
    if (!console::supports_color(stderr)) return;
    {
        const std::lock_guard lock(mutex_);
        stopping_ = false;
        drawn_ = false;
    }
    running_.store(true, std::memory_order_release);
    worker_ = std::thread([this, label = std::move(label)] {
        static constexpr std::array<const char*, 10> frames{
            "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"
        };
        std::unique_lock lock(mutex_);
        // Wait before rendering so fast responses emit zero terminal control churn.
        // 延迟 250ms 再绘制，避免快速响应产生多余的终端刷新。
        if (cv_.wait_for(lock, std::chrono::milliseconds(250), [this] { return stopping_; })) return;
        const auto started = std::chrono::steady_clock::now() - std::chrono::milliseconds(250);
        for (std::size_t idx = 0; !stopping_; ++idx) {
            drawn_ = true;
            lock.unlock();
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - started).count();
            console::draw_status(std::string(frames[idx % frames.size()]) + " " + label +
                                 "  " + std::to_string(elapsed) + "s");
            lock.lock();
            if (cv_.wait_for(lock, std::chrono::milliseconds(100), [this] { return stopping_; })) return;
        }
    });
}

void WaitSpinner::stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    bool should_clear = false;
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    {
        const std::lock_guard lock(mutex_);
        should_clear = drawn_;
        drawn_ = false;
    }
    if (should_clear) console::clear_status();
}

} // namespace mint（命名空间结束）
