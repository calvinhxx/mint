#include "runtime/event_bus.h"
#include "support/check.h"

#include <atomic>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
using namespace mint;
using Subscription = EventBus::Subscription;

static_assert(!std::is_copy_constructible_v<EventBus> && !std::is_copy_constructible_v<Subscription>);
static_assert(std::is_nothrow_move_constructible_v<Subscription> &&
              std::is_nothrow_move_assignable_v<Subscription>);

using mint::test::check;

void lifetime() {
    EventBus bus;
    const RuntimeEvent event{};
    check(bus.empty() && bus.publish(event) == 0);
    try {
        static_cast<void>(bus.subscribe({}));
        throw std::logic_error("Accepted an empty listener");
    } catch (const std::invalid_argument&) {}
    int calls = 0;
    {
        auto original = bus.subscribe([&](const auto&) { ++calls; });
        auto moved = std::move(original);
        original.reset();
        auto other = bus.subscribe([&](const auto&) { calls += 100; });
        other = std::move(moved);
        check(!bus.empty() && bus.publish(event) == 0 && calls == 1);
    }
    check(bus.empty() && bus.publish(event) == 0 && calls == 1);

    Subscription survivor;
    std::weak_ptr<int> captured;
    {
        EventBus temporary;
        auto value = std::make_shared<int>(1);
        captured = value;
        survivor = temporary.subscribe([value](const auto&) { ++*value; });
    }
    check(captured.expired());
    survivor.reset();
    survivor.reset();
}

void mutation() {
    EventBus bus;
    std::vector<int> seen;
    Subscription first, skipped, added;
    first = bus.subscribe([&, value = 1](const auto&) {
        first.reset_and_wait();
        skipped.reset();
        added = bus.subscribe([&](const auto&) { seen.push_back(4); });
        // The active callback must remain alive through its last capture access.
        // 取消自身订阅后，回调最后一次访问捕获值时仍须有效。
        seen.push_back(value);
    });
    skipped = bus.subscribe([&](const auto&) { seen.push_back(2); });
    auto last = bus.subscribe([&](const auto&) { seen.push_back(3); });
    check(bus.publish({}) == 0 && seen == std::vector<int>{1, 3});
    check(bus.publish({}) == 0 && seen == std::vector<int>{1, 3, 3, 4});
    last.reset();
    added.reset();
    check(bus.empty());
}

void cross_thread_subscription() {
    EventBus bus;
    Subscription skipped, added;
    int delivered = 0;
    auto first = bus.subscribe([&](const auto&) {
        if (delivered++) return;
        std::thread worker([&] {
            skipped.reset();
            added = bus.subscribe([&](const auto&) { delivered += 10; });
        });
        worker.join();
    });
    skipped = bus.subscribe([&](const auto&) { delivered += 100; });
    check(bus.publish({}) == 0 && delivered == 1);
    check(bus.publish({}) == 0 && delivered == 12);
}

void cross_thread_drain() {
    EventBus bus;
    std::promise<void> entered;
    std::atomic<bool> finished = false;
    std::atomic<bool> drained = false;
    auto token = bus.subscribe([&](const auto&) {
        entered.set_value();
        while (!bus.empty()) std::this_thread::yield();
        finished = true;
        throw std::runtime_error("listener error");
    });
    std::thread worker([&] {
        entered.get_future().wait();
        token.reset_and_wait();
        drained = finished.load();
    });
    const auto failures = bus.publish({});
    worker.join();
    check(drained && failures == 1 && bus.publish({}) == 0);
}

void failures() {
    EventBus bus;
    RuntimeEvent event{};
    std::vector<int> seen;
    auto a = bus.subscribe([](const auto&) { throw std::runtime_error("observer failed"); });
    auto b = bus.subscribe([&, count = 0](const auto& received) mutable {
        check(&event == &received);
        seen.push_back(++count);
    });
    auto c = bus.subscribe([](const auto&) { throw 42; });
    auto d = bus.subscribe([&](const auto&) { seen.push_back(0); });
    check(bus.publish(event) == 2);
    a.reset();
    check(bus.publish(event) == 1);
    check(seen == std::vector<int>{1, 0, 2, 0});
}

} // namespace（匿名命名空间）

int main() {
    lifetime();
    mutation();
    cross_thread_subscription();
    cross_thread_drain();
    failures();
}
