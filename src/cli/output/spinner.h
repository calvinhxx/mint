#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace mint {

// Delayed terminal status spinner that draws only after a pause and erases cleanly on stop.
// 延迟显示的终端等待旋转指示器，仅在等待超过阈值后绘制并在停止时清理。
class WaitSpinner {
public:
    WaitSpinner() = default;
    ~WaitSpinner();
    WaitSpinner(const WaitSpinner&) = delete;
    WaitSpinner& operator=(const WaitSpinner&) = delete;

    void start(std::string label = "Thinking...");
    void stop();

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool stopping_ = false;
    bool drawn_ = false;
    std::atomic<bool> running_{false};
};

} // namespace mint（命名空间结束）
