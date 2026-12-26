#include "monitor.h"
#include "core/cancellation.h"

#include <algorithm>
#include <utility>

namespace mint {

void AgentRuntime::Monitor::emit(EventData data, std::size_t child, bool buffered) {
    RuntimeEvent event{turn_id_, 0, child, std::move(data)};
    if (!std::holds_alternative<TurnStarted>(event.data))
        event.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start_);
    if (buffered) workers_.at(child - 1).push_back(std::move(event));
    else publish(event);
}

void AgentRuntime::Monitor::publish(RuntimeEvent& event) {
    event.sequence = ++sequence_;
    errors_ += bus.publish(event);
}

void AgentRuntime::Monitor::begin(TurnStarted limits, std::optional<std::uint64_t> run_balance) {
    for (auto& worker : workers_) worker.clear();
    tool_names_.clear();
    tool_access_.clear();
    ++turn_id_;
    sequence_ = errors_ = started_ = finished_ = 0;
    steps_used = 0;
    budget_ = {};
    run_balance_ = run_balance;
    external = {};
    start_ = Clock::now();
    emit(limits);
}

void AgentRuntime::Monitor::update_budget(const BudgetSnapshot& budget) {
    if (budget == budget_) return;
    budget_ = budget;
    emit(BudgetUpdated{budget});
}

std::size_t AgentRuntime::Monitor::finish(TurnStatus status, const BudgetSnapshot& budget) {
    update_budget(budget);
    emit(TurnFinished{status, budget, external});
    return errors_;
}

ModelReply AgentRuntime::Monitor::operator()(const Turn& turn) {
    // A rejected inference still uses a step. Workers report their steps after joining.
    // 被拒绝的推理仍消耗一步，子代理在汇合后报告各自消耗的步数。
    if (!turn.subagent) ++steps_used;
    // Parallel workers write to distinct slots. They never touch subscribers or shared totals.
    // 并发工作线程各自写入独立槽位，不访问订阅者或共享用量。
    const auto step = turn.steps.size() + 1;
    if (!turn.subagent && tool_names_.empty()) {
        for (const auto& tool : turn.tools) {
            tool_names_.push_back(tool.name);
            tool_access_.emplace(tool.name, tool.access);
        }
    }
    emit(InferenceStarted{step, turn.answer_only}, turn.subagent_id, turn.parallel_subagent);
    const auto started = Clock::now();
    const auto complete = [&](ExecutionStatus status, std::size_t calls) {
        const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - started);
        emit(InferenceFinished{step, status, calls, duration}, turn.subagent_id, turn.parallel_subagent);
        if (!turn.parallel_subagent) update_budget(models_.budget_snapshot());
    };
    ModelReply reply;
    try {
        reply = models_(turn, run_balance_);
    } catch (const Cancelled&) {
        complete(ExecutionStatus::Cancelled, 0);
        throw;
    } catch (...) {
        complete(ExecutionStatus::Failed, 0);
        throw;
    }
    complete(ExecutionStatus::Succeeded, reply.calls.size());
    return reply;
}

void AgentRuntime::Monitor::notify_retry(InferenceRetry event, std::size_t child, bool buffered,
                                         const TurnOptions& options) {
    if (!options.on_retry) return;
    try {
        options.on_retry(event, child, buffered);
    } catch (...) {
        ++errors_;
    }
}

void AgentRuntime::Monitor::retry(InferenceRetry event, std::size_t child, bool buffered, const TurnOptions& options) {
    emit(event, child, buffered);
    if (!buffered) notify_retry(event, child, false, options);
}

void AgentRuntime::Monitor::flush_workers(const TurnOptions& options) {
    // The agent has joined the entire pair. Publish in launch order and report one combined budget.
    // 代理已经等待两个工作线程退出。按启动顺序投递事件，再统一报告合并后的预算。
    for (auto& worker : workers_) {
        for (auto& event : worker) {
            publish(event);
            if (const auto* retry = std::get_if<InferenceRetry>(&event.data))
                notify_retry(*retry, event.subagent_id, true, options);
        }
        worker.clear();
    }
    update_budget(models_.budget_snapshot());
}

AgentEvents AgentRuntime::Monitor::observe(const AgentEvents& callbacks, const Agent& agent,
                                           const TurnOptions& options, const TaskBoard* board) {
    AgentEvents events;
    if (callbacks.progress) events.progress = std::cref(callbacks.progress);
    events.tool_started = [this, &callbacks](std::size_t step, const ToolCall& call) {
        // Only publish a host-declared name. An unknown name may contain arbitrary model output.
        // 仅发布宿主声明的名称，未知工具名可能包含任意模型输出。
        const auto name = std::ranges::find(tool_names_, call.name);
        const bool known = !step || name != tool_names_.end();
        const auto access_it = known ? tool_access_.find(call.name) : tool_access_.end();
        const auto access = access_it != tool_access_.end() ? access_it->second : ToolAccess::ReadOnly;
        emit(ToolStarted{step, ++started_, known ? call.name : "unknown", access});
        if (callbacks.tool_started) callbacks.tool_started(step, call);
    };
    events.tool_finished = [this, &callbacks](std::size_t step, const ToolCall& call, const ToolResult& result) {
        // The scheduler publishes all results in call order, including parallel reads.
        // 调度器始终按调用顺序发布结果，包括并行读取。
        const auto status = result.failed ? ExecutionStatus::Failed : ExecutionStatus::Succeeded;
        emit(ToolFinished{step, ++finished_, status, result.reused, result.duration});
        if (callbacks.tool_finished) callbacks.tool_finished(step, call, result);
    };
    events.plan_updated = [this, &callbacks](const TaskPlan& plan) {
        PlanUpdated update{plan.steps().size(), 0, 0, 0};
        for (std::size_t i = 0; i < plan.steps().size(); ++i) {
            const auto& status = plan.steps()[i].status;
            if (status == "completed") ++update.completed;
            if (status == "blocked") ++update.blocked;
            if (status == "in_progress") update.active_step = i + 1;
        }
        emit(update);
        if (callbacks.plan_updated) callbacks.plan_updated(plan);
    };
    events.parallel_started = [this, &callbacks](std::size_t step, std::size_t workers) {
        emit(ParallelReadsStarted{step, workers});
        if (callbacks.parallel_started) callbacks.parallel_started(step, workers);
    };
    events.parallel_subagents_started = [this, &callbacks, board] {
        // Claims are complete before this event. Ignore earlier terminal tasks.
        // 此事件触发前本组任务已登记，忽略先前已结束的任务。
        std::size_t width = 0;
        if (board) {
            for (const auto& task : board->snapshot())
                if (task.state == TaskState::Running) ++width;
        }
        emit(ParallelSubagentsStarted{width});
        if (callbacks.parallel_subagents_started) callbacks.parallel_subagents_started();
    };
    events.subagent_started = [this, &callbacks, &agent](std::size_t id) {
        const bool managed = agent.external_backend(id);
        if (managed) ++external.scheduled;
        emit(SubagentStarted{managed}, id);
        if (callbacks.subagent_started) callbacks.subagent_started(id);
    };
    events.subagent_finished = [this, &callbacks, &agent, &options](std::size_t id, std::size_t requests,
                                                                     std::size_t calls) {
        steps_used += requests;
        flush_workers(options);
        const bool managed = agent.external_backend(id);
        // Only accepted external reports carry usage. Native tasks also count partial work.
        // 外部任务仅在报告被接收后返回用量，原生任务也计算中途取消前已完成的工作。
        if (managed && requests) {
            ++external.completed;
            external.requests += requests;
            external.calls += calls;
        }
        emit(SubagentFinished{requests, calls, managed}, id);
        if (callbacks.subagent_finished) callbacks.subagent_finished(id, requests, calls);
    };
    return events;
}

} // namespace mint（命名空间结束）
