#include "core/plan.h"
#include "core/text.h"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

constexpr std::uint64_t max_count = 1'000'000'000;

bool valid_line(std::string_view text, std::size_t limit) {
    return !text.empty() && text.size() <= limit && text.front() != ' ' && text.back() != ' ' &&
           text.find_first_of("\t\r\n") == text.npos && is_text(text) && !unsafe_display(text);
}

} // namespace（匿名命名空间）

bool valid_task_owner(std::string_view owner) noexcept {
    if (owner.empty() || owner.size() > 32) return false;
    for (const char ch : owner) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

TaskPlan TaskPlan::restore(std::vector<PlanStep> steps, std::string explanation) {
    if (steps.empty() || steps.size() > max_plan_steps)
        throw std::invalid_argument("A plan requires 1 to 8 steps.");
    if (!explanation.empty() && !valid_line(explanation, 320))
        throw std::invalid_argument("Use one line of up to 320 UTF-8 bytes for the plan explanation.");
    std::set<std::string_view> names;
    std::set<std::string_view> active_owners;
    bool active = false;
    for (const auto& item : steps) {
        if (!valid_line(item.step, 160) || !names.insert(item.step).second)
            throw std::invalid_argument("Use unique single-line steps of 1 to 160 UTF-8 bytes.");
        if (!item.owner.empty()) {
            if (!valid_task_owner(item.owner))
                throw std::invalid_argument("Invalid plan step owner.");
            if (item.status != "completed" && !active_owners.insert(item.owner).second)
                throw std::invalid_argument("Duplicate active plan step owner.");
        }
        if (item.status == "in_progress") {
            if (active) throw std::invalid_argument("Only one step can be in_progress.");
            active = true;
        } else if (item.status == "blocked") {
            if (explanation.empty()) throw std::invalid_argument("Explain what blocks the plan.");
        } else if (item.status != "pending" && item.status != "completed") {
            throw std::invalid_argument("Unknown plan status.");
        }
        if (item.ok > max_count || item.failed > max_count || item.reused > max_count)
            throw std::invalid_argument("Invalid plan counters.");
    }
    TaskPlan plan;
    plan.steps_ = std::move(steps);
    plan.explanation_ = std::move(explanation);
    return plan;
}

void TaskPlan::update(const PlanItems& items, std::string explanation) {
    // Match by exact label so reordering a plan cannot transfer counts to a different task.
    // 按完整名称匹配，避免调整计划顺序时把工具计数转移到其他任务。
    std::vector<PlanStep> next;
    for (const auto& item : items) {
        const auto previous = std::ranges::find(steps_, item.step, &PlanStep::step);
        PlanStep step{item.step, item.status};
        if (previous != steps_.end()) {
            step.ok = previous->ok;
            step.failed = previous->failed;
            step.reused = previous->reused;
        }
        step.owner = item.owner;
        next.push_back(std::move(step));
    }
    *this = restore(std::move(next), std::move(explanation));
}

void TaskPlan::record(bool failed, bool reused) {
    const auto active = std::ranges::find(steps_, "in_progress", &PlanStep::status);
    if (active == steps_.end()) return;
    auto& count = failed ? active->failed : reused ? active->reused : active->ok;
    if (count < max_count) ++count;
}

bool TaskPlan::complete() const {
    return !empty() && std::ranges::all_of(steps_, [](const auto& item) { return item.status == "completed"; });
}

std::string TaskPlan::summary() const {
    if (empty()) return "No plan.";
    const auto done = std::ranges::count(steps_, "completed", &PlanStep::status);
    return "Plan " + std::to_string(done) + "/" + std::to_string(steps_.size()) + " completed";
}

std::string TaskPlan::render() const {
    auto out = summary() + "\n";
    std::size_t index = 0;
    for (const auto& item : steps_) {
        out += "  " + std::to_string(++index) + ". [" + item.status + "] " + item.step;
        if (!item.owner.empty()) out += " [owner=" + item.owner + "]";
        if (item.ok || item.failed || item.reused)
            out += "  (ok=" + std::to_string(item.ok) + " failed=" + std::to_string(item.failed) +
                   " reused=" + std::to_string(item.reused) + ")";
        out += '\n';
    }
    if (!explanation_.empty()) out += "  " + explanation_ + "\n";
    return out;
}

} // namespace mint（命名空间结束）
