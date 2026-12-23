#include "runtime/execution_trace.h"
#include "runtime/event_bus.h"
#include "support/check.h"

#include <chrono>
#include <functional>
#include <string>
#include <variant>

namespace {
using namespace mint;
using namespace std::chrono_literals;

using mint::test::check;

void boundaries() {
    ExecutionTrace history;
    EventBus bus;
    auto subscription = bus.subscribe(std::ref(history));
    const TurnFinished done{TurnStatus::Completed, {}};
    bus.publish({1, 2, 0, done});
    bus.publish({2, 1, 0, TurnStarted{}});
    bus.publish({1, 3, 0, done});
    check(history.turns().empty() && !history.latest());
    bus.publish({2, 2, 0, done});
    check(history.latest() && history.latest() == history.find(2));
    bus.publish({3, 1, 0, TurnStarted{}});
    check(history.latest()->id == 2 && !history.find(3));
    history.clear();
    bus.publish({3, 2, 0, done});
    check(!history.latest() && !history.find(2));

    for (std::uint64_t id = 1; id <= ExecutionTrace::max_turns + 1; ++id) {
        const auto status = id == 2 ? TurnStatus::Cancelled :
                            id == 3 ? TurnStatus::Failed : TurnStatus::SaveFailed;
        bus.publish({id, 1, 0, TurnStarted{}});
        bus.publish({id, 2, 0, TurnFinished{status, {}}});
        check(history.latest() && history.latest()->id == id);
        check(std::get<TurnFinished>(history.latest()->events.back().data).status == status);
    }
    check(history.turns().size() == ExecutionTrace::max_turns && !history.find(1));
    check(history.find(2) == &history.turns().front());
}

void overflow() {
    ExecutionTrace history;
    constexpr auto count = ExecutionTrace::max_events + 5;
    history({1, 1, 0, TurnStarted{8, 16}});
    for (std::size_t i = 2; i < count; ++i)
        history({1, i, 0, InferenceStarted{i, false}});
    history({1, count, 0, TurnFinished{TurnStatus::Failed, {.requests = 8}}});
    const auto* turn = history.latest();
    check(turn && turn->omitted == 5 && turn->events.size() == ExecutionTrace::max_events);
    check(std::holds_alternative<TurnStarted>(turn->events.front().data));
    check(turn->events.back().sequence == count);
    check(std::get<TurnFinished>(turn->events.back().data).budget.requests == 8);
}

void metadata() {
    ExecutionTrace history;
    const auto name = std::string(125, 'a') + "读";
    history({1, 1, 0, TurnStarted{}});
    // Child events retain delivery order even when the second worker executed earlier.
    // 即使第二个工作线程执行得更早，也保留子代理事件的投递顺序。
    history({1, 2, 1, ToolStarted{1, 1, name}, 12us});
    history({1, 3, 2, ToolStarted{1, 2, name + "读"}, 7us});
    history({1, 4, 0, ToolStarted{1, 3, "bad\nname"}});
    history({1, 5, 0, ToolStarted{1, 4, "bad\xff"}});
    history({1, 6, 0, ToolStarted{1, 5, "bad\xe2\x80\xae"}});
    history({1, 7, 0, TurnFinished{TurnStatus::Completed, {}}});
    const auto& events = history.turns().at(0).events;
    check(events.size() == 7 && std::get<ToolStarted>(events[1].data).name == name);
    check(events[1].elapsed == 12us && events[2].elapsed == 7us && events[2].subagent_id == 2);
    for (std::size_t i = 2; i < 6; ++i) {
        const auto& tool = std::get<ToolStarted>(events[i].data);
        check(events[i].sequence == i + 1 && tool.index == i && tool.name == "unknown");
    }
}
} // namespace（匿名命名空间）

int main() {
    boundaries();
    overflow();
    metadata();
}
