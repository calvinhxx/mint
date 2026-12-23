#pragma once

#include <atomic>
#include <stdexcept>

namespace mint {

// Never block a callback that attempts to start another turn on this same router.
// 回调尝试复用当前路由器开启另一轮时，立即拒绝，避免阻塞。
class RuntimeOperation {
public:
    explicit RuntimeOperation(std::atomic_flag& busy) : busy_(busy) {
        if (busy_.test_and_set()) throw std::logic_error("Agent runtime is busy.");
    }
    ~RuntimeOperation() { busy_.clear(); }
    RuntimeOperation(const RuntimeOperation&) = delete;
    RuntimeOperation& operator=(const RuntimeOperation&) = delete;

private:
    std::atomic_flag& busy_;
};

} // namespace mint（命名空间结束）
