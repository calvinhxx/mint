#include "progress.h"
#include "agent/agent.h"

#include <algorithm>

namespace mint {
namespace {

bool same_batch(const ModelReply& a, const ModelReply& b) {
    return std::ranges::equal(a.calls, b.calls, [](const ToolCall& left, const ToolCall& right) {
        return left.name == right.name && left.arguments == right.arguments;
    });
}

} // namespace（匿名命名空间）

bool only_repeated_reads(const Step& step) {
    // A recovered report can unlock a new dependent investigation in the next batch.
    // 已恢复的报告可在下一批次解锁新的依赖调查。
    return !step.results.empty() && std::ranges::all_of(step.results, &ToolResult::reused) &&
           std::ranges::none_of(step.reply.calls, [](const ToolCall& call) { return call.name == "delegate_task"; });
}

void guide_work(const Turn& turn, Step& step, std::size_t requests, std::size_t calls,
                std::optional<std::size_t> estimate, bool verify) {
    const auto& batch = step.reply.calls;
    const bool solo = batch.size() == 1 && batch.front().name != "read_files";
    const bool serial = solo && !turn.steps.empty() && turn.steps.back().reply.calls.size() == 1 &&
                        turn.steps.back().reply.calls.front().name != "read_files";
    const bool plan_only = solo && batch.front().name == "update_plan";
    bool edited = false;
    for (std::size_t i = 0; i < batch.size(); ++i) {
        const auto spec = std::ranges::find(turn.tools, batch[i].name, &ToolSpec::name);
        if (spec != turn.tools.end() && spec->access == ToolAccess::Write && !step.results[i].failed)
            edited = true;
    }
    // Recompute after each batch. Never turn a cost forecast into permission to spend.
    // 每批结束后重新估算。费用预测不能用来放宽支出限制。
    const auto room = std::min(requests, estimate.value_or(requests));
    const bool repair = verify && calls >= 2 && room >= 3 &&
        std::ranges::none_of(turn.steps, [](const auto& prior) {
            return prior.feedback_kind == FeedbackKind::Verification;
        });
    if (room > 3 && calls > 2 && !serial && !plan_only && !(edited && verify)) return;
    if (!step.notice.empty()) step.notice += '\n';
    step.notice += "Mint: ";
    if (requests == 1 || !calls || only_repeated_reads(step)) {
        step.notice += "Final text answer now. No more tools. State any unfinished work.";
        return;
    }
    step.notice += std::to_string(requests) + " requests left including the answer, " +
                   std::to_string(calls) + " tool slots.";
    if (room < requests)
        step.notice += " Recent token use suggests room for about " + std::to_string(room) + " similar requests.";
    if (repair)
        step.notice += room == 3 ? " Submit next if ready to leave two requests for repair." :
            " Aim to submit within " + std::to_string(room - 2) + " requests to leave two for repair.";
    if (edited && verify) step.notice += " If edits are complete, submit text now for verification.";
    if (room <= 1) step.notice += " Prefer a concise answer now. Explain any remaining work.";
    else if (room == 2 || calls == 1) step.notice += " Finish essential work in one batch or answer now.";
    else if (serial || plan_only)
        step.notice += " Group independent calls. Skip standalone plan updates.";
}

void ProgressGuard::before_batch(const Turn& turn, const ModelReply& reply) const {
    if (repeats_ >= 2 && !turn.steps.empty() && same_batch(turn.steps.back().reply, reply))
        throw TaskStalled("Task stalled. Stopped before repeating the same unsuccessful batch again.");
}

void ProgressGuard::after_batch(const Turn& turn, Step& step, const TaskPlan* plan) {
    bool advanced = false;
    if (plan) {
        std::string state;
        for (const auto& item : plan->steps()) state += item.status + " " + item.step + "\n";
        advanced = state != last_plan_;
        if (advanced) {
            last_plan_ = std::move(state);
            unchanged_ = 0;
        } else if (!plan->complete() && ++unchanged_ == 3) {
            if (!step.notice.empty()) step.notice += '\n';
            step.notice += "Mint: the plan has not changed for three batches. Reconcile it with the evidence. "
                           "Explain blockers or update steps if needed.";
        }
    }
    for (std::size_t i = 0; i < step.results.size(); ++i) {
        const auto& result = step.results[i];
        if (!result.failed && !result.reused && (!plan || step.reply.calls[i].name != "update_plan"))
            advanced = true;
    }
    if (advanced) repeats_ = 0;
    else if (repeats_ && !turn.steps.empty() && same_batch(turn.steps.back().reply, step.reply)) {
        ++repeats_;
        if (!step.notice.empty()) step.notice += '\n';
        step.notice += "Mint: repeated tool calls made no progress. Change approach or explain the blocker. "
                       "The same batch will be stopped before execution.";
    } else repeats_ = 1;
}

} // namespace mint（命名空间结束）
