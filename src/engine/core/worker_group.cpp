#include "core/worker_group.h"
#include "core/cancellation.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace mint {

// The caller polls its cancellation source. Workers see only a shared stop flag.
// 调用线程轮询取消信号，工作线程只读取共享停止标志。
void run_group(std::size_t count, const std::function<bool()>& cancelled, const GroupWorker& run) {
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::condition_variable ready;
    std::size_t finished = 0;
    std::exception_ptr failure;
    std::vector<std::thread> workers;
    workers.reserve(count);
    const auto abort_group = [&](std::exception_ptr error) {
        std::lock_guard guard(mutex);
        if (!failure) failure = error;
        stop.store(true);
        ready.notify_one();
    };
    try {
        for (std::size_t i = 0; i < count && !stop.load(); ++i) {
            check_cancelled(cancelled);
            workers.emplace_back([&, i] {
                try {
                    run(i, [&] { return stop.load(); });
                    std::lock_guard guard(mutex);
                    ++finished;
                    ready.notify_one();
                } catch (...) {
                    abort_group(std::current_exception());
                }
            });
        }
        for (;;) {
            check_cancelled(cancelled);
            std::unique_lock lock(mutex);
            if (ready.wait_for(lock, std::chrono::milliseconds(10),
                               [&] { return failure || finished == count; })) break;
        }
    } catch (...) {
        // Thread creation and the caller's cancellation callback can also fail.
        // 创建线程或调用方的取消回调也可能失败。
        abort_group(std::current_exception());
    }
    for (auto& worker : workers) worker.join();
    if (failure) std::rethrow_exception(failure);
    check_cancelled(cancelled);
}

} // namespace mint（命名空间结束）
