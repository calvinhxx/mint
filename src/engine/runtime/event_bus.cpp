#include "runtime/event_bus.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace mint {

struct EventBus::Slot {
    explicit Slot(Listener value) : callback(std::move(value)) {}
    Listener callback;
    std::size_t running = 0;
    std::thread::id owner;
};

struct EventBus::State {
    std::mutex mutex;
    std::condition_variable idle;
    std::vector<std::shared_ptr<Slot>> listeners;
    std::size_t depth = 0;
};

EventBus::EventBus() : state_(std::make_shared<State>()) {}

EventBus::Subscription& EventBus::Subscription::operator=(Subscription&& other) noexcept {
    if (this != &other) {
        reset();
        state_ = std::move(other.state_);
        listener_ = std::move(other.listener_);
    }
    return *this;
}

void EventBus::Subscription::reset() noexcept { release(false); }
void EventBus::Subscription::reset_and_wait() noexcept { release(true); }

void EventBus::Subscription::release(bool wait) noexcept {
    const auto state = state_.lock();
    const auto listener = listener_.lock();
    state_.reset();
    listener_.reset();
    if (!state || !listener) return;
    std::unique_lock lock(state->mutex);
    auto& slots = state->listeners;
    const auto it = std::ranges::find(slots, listener);
    if (it == slots.end()) return;
    if (state->depth) it->reset();
    else slots.erase(it);
    if (wait && listener->owner != std::this_thread::get_id())
        state->idle.wait(lock, [&] { return !listener->running; });
}

EventBus::Subscription EventBus::subscribe(Listener listener) {
    if (!listener) throw std::invalid_argument("Missing runtime event listener.");
    auto slot = std::make_shared<Slot>(std::move(listener));
    const std::lock_guard lock(state_->mutex);
    state_->listeners.push_back(slot);
    Subscription token;
    token.state_ = state_;
    token.listener_ = slot;
    return token;
}

bool EventBus::empty() const noexcept {
    const std::lock_guard lock(state_->mutex);
    return std::ranges::all_of(state_->listeners, [](const auto& slot) { return !slot; });
}

std::size_t EventBus::publish(const RuntimeEvent& event) noexcept {
    const auto state = state_;
    std::unique_lock lock(state->mutex);
    auto& slots = state->listeners;
    ++state->depth;
    std::size_t failures = 0;
    // Indexing survives appends. Pin only the active callback in case it unsubscribes itself.
    // 追加订阅不会改变已有索引。仅保留正在执行的回调，防止它取消自身订阅时被销毁。
    for (std::size_t i = 0, end = slots.size(); i < end; ++i) {
        auto listener = slots[i];
        if (!listener) continue;
        ++listener->running;
        listener->owner = std::this_thread::get_id();
        // Neither the callback nor its captures' destructors may run under the subscription lock.
        // 回调及其捕获对象的析构函数都不能在持有订阅锁时运行。
        lock.unlock();
        try {
            listener->callback(event);
        } catch (...) {
            ++failures;
        }
        lock.lock();
        if (!--listener->running && !slots[i]) state->idle.notify_all();
        if (!slots[i]) {
            lock.unlock();
            listener.reset();
            lock.lock();
        }
    }
    if (!--state->depth) std::erase(slots, nullptr);
    return failures;
}

} // namespace mint（命名空间结束）
