#pragma once

#include "runtime/event.h"

#include <cstddef>
#include <functional>
#include <memory>

namespace mint {

// Publish on the owner thread. Subscriptions may be added or released from another thread.
// 事件在所属线程上发布。其他线程可以添加或解除订阅。
class EventBus {
    struct State;
    struct Slot;

public:
    using Listener = std::function<void(const RuntimeEvent&)>;

    class Subscription {
    public:
        Subscription() = default;
        Subscription(const Subscription&) = delete;
        Subscription& operator=(const Subscription&) = delete;
        Subscription(Subscription&&) noexcept = default;
        Subscription& operator=(Subscription&& other) noexcept;
        ~Subscription() { reset(); }

        void reset() noexcept;
        // Also drain an active callback on another thread. A callback never waits for itself.
        // 同时等待其他线程中正在执行的回调结束，回调不会等待自身。
        void reset_and_wait() noexcept;

    private:
        friend class EventBus;
        void release(bool wait) noexcept;
        std::weak_ptr<State> state_;
        std::weak_ptr<Slot> listener_;
    };

    EventBus();
    EventBus(const EventBus&) = delete;
    EventBus& operator=(const EventBus&) = delete;

    [[nodiscard]] Subscription subscribe(Listener listener);
    bool empty() const noexcept;

    // Notify in registration order and count failures. New listeners start with the next event.
    // 按注册顺序通知并统计失败次数。新增监听器从下一条事件开始接收通知。
    std::size_t publish(const RuntimeEvent& event) noexcept;

private:
    std::shared_ptr<State> state_;
};

} // namespace mint（命名空间结束）
