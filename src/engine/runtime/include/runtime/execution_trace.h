#pragma once

#include "runtime/event.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace mint {

struct TurnTrace {
    std::uint64_t id = 0;
    std::vector<RuntimeEvent> events;
    std::size_t omitted = 0;
};

// Subscribe by reference to one runtime. Only finished turns are visible, oldest first.
// 按引用订阅单个运行时。只展示已结束的轮次，按从早到晚排列。
class ExecutionTrace {
public:
    static constexpr std::size_t max_turns = 6;
    static constexpr std::size_t max_events = 1024;

    void operator()(const RuntimeEvent& event);
    const std::deque<TurnTrace>& turns() const { return turns_; }
    const TurnTrace* latest() const { return turns_.empty() ? nullptr : &turns_.back(); }
    const TurnTrace* find(std::uint64_t id) const;
    void clear();

private:
    TurnTrace active_;
    std::deque<TurnTrace> turns_;
};

} // namespace mint（命名空间结束）
