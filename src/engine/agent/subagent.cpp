#include "agent/agent.h"
#include "core/cancellation.h"
#include "core/text.h"
#include "core/worker_group.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>

namespace mint {
namespace {

ToolResult validate_task(const ToolSpec& spec, const ToolCall& call) {
    std::string task;
    try {
        auto args = ToolRegistry::validate(spec, call.arguments);
        task = std::get<std::string>(std::move(args.at("task")));
    } catch (const std::invalid_argument& error) {
        return {call.id, error.what(), true};
    }
    if (task.size() > 2048 || task.find_first_not_of(" \t\r\n") == task.npos ||
        !is_text(task) || unsafe_display(task))
        return {call.id, "Provide a nonempty task of up to 2048 UTF-8 bytes.", true};
    return {call.id, std::move(task)};
}

std::string bounded_report(std::string report) {
    constexpr std::string_view marker = "\n[subagent report truncated]";
    if (report.size() > 4096) {
        auto end = 4096 - marker.size();
        while (end && (report[end] & 0xc0) == 0x80) --end;
        report.resize(end);
        report += marker;
    }
    return clean_output(report);
}

} // namespace（匿名命名空间）

const ToolSpec& Agent::delegation_tool() {
    static const ToolSpec spec{
        "delegate_task", "Ask an isolated read-only agent to investigate one question in this project. "
                         "Only the report returns.",
        {{"task", ParameterType::String, "Self-contained question, up to 2048 UTF-8 bytes."}}};
    return spec;
}

std::vector<ToolResult> Agent::delegate(std::span<const ToolCall> pending, Counts& counts,
                                        const AgentEvents& events, const TurnOptions& options,
                                        const std::function<void(const ToolCall&)>& start) const {
    const auto& cancelled = options.cancelled;
    const auto& call = pending.front();
    std::vector<ToolResult> results{validate_task(delegation_tool(), call)};
    if (results.front().failed) return results;
    if (counts.children >= config_.max_subagents)
        return {{call.id, "Subagent limit reached. Use the available evidence.", true}};

    // Keep the answer and, for verified work, a repair and resubmission on the parent.
    // 为主代理保留作答机会，需要验收时还预留修复和重新提交的空间。
    auto remaining = config_.max_steps - counts.requests;
    auto calls = config_.max_calls - counts.calls;
    if (config_.verification) {
        if (options.request_estimate)
            remaining = std::min(remaining, options.request_estimate().value_or(remaining));
        const std::size_t reserve = counts.repairing ? 1 : 2;
        remaining -= std::min(remaining, reserve);
        calls -= std::min(calls, reserve);
    }
    if (remaining < 3 || !calls)
        return {{call.id, "Insufficient shared budget to delegate. Continue locally.", true}};
    if (can_pair()) {
        const auto budget_width = remaining >= 1 ? (remaining - 1) / 2 : std::size_t{0};
        auto max_width = std::min({config_.max_subagents - counts.children,
                                   AgentConfig::subagent_limit,
                                   config_.max_parallel_reads,
                                   calls,
                                   pending.size(),
                                   budget_width});
        // External backends keep their fixed 2-slot contract on the first batch.
        // 外部后端在首批委派中保持原有的双槽位约束。
        if (backends_[0]) max_width = counts.children ? 1 : std::min(max_width, backends_.size());
        for (std::size_t i = 1; i < max_width; ++i) {
            if (pending[i].name != delegation_tool().name) break;
            auto extra = validate_task(delegation_tool(), pending[i]);
            if (extra.failed) break;
            start(pending[i]);
            results.push_back(std::move(extra));
        }
    }

    const auto width = results.size();
    const auto first_id = counts.children + 1;
    counts.children += width;
    TaskBoard local;
    auto& board = options.task_board ? *options.task_board : local;
    std::vector<AgentReport> reports(width);
    const auto run_task = [&](std::size_t i, const std::function<bool()>& stopped) {
        const auto task_id = first_id + i;
        const auto started = std::chrono::steady_clock::now();
        const auto share = [&](std::size_t available) {
            return available / width + (i < available % width ? 1 : 0);
        };
        // Only the caller polls the host. Parallel workers receive the group's stop flag.
        // 只有调用线程轮询宿主取消信号，并发工作线程读取组内停止标志。
        const auto child_stopped = [&] { return (stopped && stopped()) || board.is_cancelled(task_id); };
        auto& report = reports[i];
        auto& result = results[i];
        try {
            investigate({
                .task = std::move(result.output),
                .id = task_id,
                .parallel = width > 1,
                .max_steps = std::min<std::size_t>(3, share(remaining - 1)),
                .max_calls = std::min<std::size_t>(6, share(calls)),
                .max_parallel_reads = share(config_.max_parallel_reads),
                .cancelled = child_stopped,
                .parallel_group_start = first_id,
                .parallel_group_size = width,
                .parallel_slot = i}, options, report);
            result.output = bounded_report(std::move(report.text));
            board.finish(task_id, TaskState::Completed, report.requests, report.calls);
        } catch (const Cancelled&) {
            board.finish(task_id, TaskState::Cancelled, report.requests, report.calls);
            if (!board.is_cancelled(task_id) || (stopped && stopped())) throw;
            result.output = "Subagent task cancelled by parent.";
            result.failed = true;
        } catch (...) {
            board.finish(task_id, TaskState::Failed, report.requests, report.calls);
            throw;
        }
        result.duration = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started);
    };

    std::size_t claimed = 0;
    try {
        for (; claimed < width; ++claimed) {
            const auto id = first_id + claimed;
            board.claim(id, "subagent-" + std::to_string(id), results[claimed].output, external_backend(id));
        }
        if (width > 1 && events.parallel_subagents_started) events.parallel_subagents_started();
        for (std::size_t i = 0; i < width; ++i) {
            check_cancelled(cancelled);
            if (events.subagent_started) events.subagent_started(first_id + i);
        }
        if (width > 1) run_group(width, cancelled, run_task);
        else run_task(0, cancelled);
    } catch (...) {
        // A launch can stop after claiming a slot. finish() preserves any recorded terminal state.
        // 槽位登记后启动仍可能中断。finish() 会保留已经记录的终态。
        for (std::size_t i = 0; i < claimed; ++i)
            board.finish(first_id + i, TaskState::Cancelled, 0, 0);
        throw;
    }

    // Only the caller advances the parent's limits and publishes results in launch order.
    // 仅由调用线程更新主代理的限额计数，并按启动顺序发布结果。
    for (std::size_t i = 0; i < width; ++i) {
        check_cancelled(cancelled);
        const auto& report = reports[i];
        counts.requests += report.requests;
        counts.calls += report.calls;
        if (events.subagent_finished) events.subagent_finished(first_id + i, report.requests, report.calls);
    }
    return results;
}

} // namespace mint（命名空间结束）
