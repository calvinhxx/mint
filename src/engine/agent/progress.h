#pragma once

#include "core/model.h"
#include "core/plan.h"

namespace mint {

bool only_repeated_reads(const Step& step);

void guide_work(const Turn& turn, Step& step, std::size_t requests, std::size_t calls,
                std::optional<std::size_t> estimate, bool verify);

// Per-turn observation only. Never request another inference just to refresh a plan.
// 仅观察本轮执行情况，不为刷新计划额外发起推理。
class ProgressGuard {
public:
    void before_batch(const Turn& turn, const ModelReply& reply) const;
    void after_batch(const Turn& turn, Step& step, const TaskPlan* plan);

private:
    std::string last_plan_;
    std::size_t unchanged_ = 0;
    std::size_t repeats_ = 0;
};

} // namespace mint（命名空间结束）
