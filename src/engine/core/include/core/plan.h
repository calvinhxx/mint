#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

inline constexpr std::size_t max_plan_steps = 8;

bool valid_task_owner(std::string_view owner) noexcept;

// A model can propose labels and statuses. Only the harness supplies tool counts.
// 模型只能提出步骤名称和状态。工具计数由运行框架独立记录。
struct PlanItem {
    std::string step;
    std::string status;
    std::string owner{};
    bool operator==(const PlanItem&) const = default;
};
using PlanItems = std::vector<PlanItem>;

struct PlanStep {
    std::string step;
    std::string status;
    std::uint64_t ok = 0;
    std::uint64_t failed = 0;
    std::uint64_t reused = 0;
    std::string owner{};
};

class TaskPlan {
public:
    static TaskPlan restore(std::vector<PlanStep> steps, std::string explanation);
    void update(const PlanItems& items, std::string explanation);
    void record(bool failed, bool reused);
    bool empty() const { return steps_.empty(); }
    bool complete() const;
    const std::vector<PlanStep>& steps() const { return steps_; }
    const std::string& explanation() const { return explanation_; }
    std::string summary() const;
    std::string render() const;

private:
    std::vector<PlanStep> steps_;
    std::string explanation_;
};

} // namespace mint（命名空间结束）
