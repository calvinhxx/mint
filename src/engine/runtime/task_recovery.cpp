#include "task_recovery.h"

#include <stdexcept>
#include <utility>

namespace mint {

void TaskRecovery::begin(const std::string& question, const AgentConfig& config, TurnOptions& options) {
    const auto& paused = state_.session.paused();
    if (options.mode == TaskMode::Approve &&
        (!state_.session.awaiting_approval() || state_.session.history().empty()))
        throw std::runtime_error("No proposal awaiting approval.");
    // Acquire before publishing or contacting a provider. A crashed process releases this OS lock.
    // 在发布进度或调用服务商前获取系统锁，进程崩溃后由系统释放。
    if ((options.durable || (paused && paused->durable)) && !state_.name.empty() && storage_)
        lease_ = storage_->acquire_task(state_);
    progress_.plan_only = options.plan_only(state_.session);
    if (config.worker_edits && !progress_.plan_only) result_.worker_merge.emplace();
    if (config.verification && !progress_.plan_only)
        progress_.verification = ToolRegistry::action_id(config.verification->name, config.verification->arguments);
    if (options.mode == TaskMode::Continue) {
        if (!paused) throw std::runtime_error("No interrupted task.");
        if (paused->verification && paused->verification != progress_.verification)
            throw std::runtime_error("Resume with the original verification command.");
        const auto verification = progress_.verification;
        progress_ = *paused;
        progress_.verification = verification;
        options.durable = options.durable || paused->durable;
        for (auto& worker : progress_.workers)
            if (worker.status == "running" || worker.status == "staged") worker.status = "cancelled";
    } else {
        if (options.durable && paused)
            throw std::runtime_error("Continue or clear the paused task before starting a durable task.");
        const auto& input = options.recovery_prompt ? *options.recovery_prompt : question;
        if (input.size() <= PausedTask::max_question) progress_.question = input;
        if (options.mode == TaskMode::Approve && !state_.session.history().empty()) {
            progress_.proposal = state_.session.proposal_key(state_.session.history().size() / 2 - 1);
            progress_.plan = state_.session.plan();
        }
    }
    if (!options.durable) return;
    if (!storage_ || state_.name.empty()) throw std::runtime_error("Durable tasks need a named session.");
    if (progress_.question.find_first_not_of(" \t\r\n") == std::string::npos ||
        !options.attachments.empty() || options.validate_output || !options.output_schema_json.empty())
        throw std::runtime_error("Durable tasks require a recoverable text prompt of at most 8192 bytes.");
    progress_.durable = true;
    result_.durable = true;
    checkpoint();
    // Coalesce results of parallel reads into a single publication before the next action.
    // 同一批并行读取的计数在下个动作前合并写入一次。
    options.before_action = [this, next = std::move(options.before_action)] {
        if (counts_changed_) checkpoint();
        if (next) next();
    };
}

void TaskRecovery::checkpoint() {
    if (!progress_.durable || result_.save_failed) return;
    if (state_.requires_resume) throw std::runtime_error("Resume the session before continuing.");
    // Keep edit-journal publications and worker milestones on the same revision chain.
    // 文件编辑日志与子任务里程碑共用同一条版本链。
    state_.session.pause(progress_);
    try {
        storage_->save_progress(state_);
        saved_ = true;
        counts_changed_ = false;
    } catch (...) {
        result_.save_failed = true;
        // Never retry a stale write during turn finalization, even after a partial publication.
        // 即使部分发布已经完成，轮次收尾时也不能重试过期写入。
        state_.requires_resume = true;
        throw;
    }
}

void TaskRecovery::observe(AgentEvents& observed, const AgentEvents& host) {
    observed.worker_merge_accepted = [this, &host](std::size_t files, bool verified) {
        result_.worker_merge = WorkerMerge{files, true, verified};
        if (host.worker_merge_accepted) host.worker_merge_accepted(files, verified);
    };
    observed.guidance_received = [this, &host](std::string_view text) {
        worked_ = true;
        if (!progress_.question.empty()) {
            if (text.size() <= PausedTask::max_question - progress_.question.size()) progress_.question += text;
            else if (progress_.durable) throw std::runtime_error("Guidance exceeds the durable prompt limit. Not applied.");
            else progress_.question.clear();
        }
        checkpoint();
        if (host.guidance_received) host.guidance_received(text);
    };
    observed.action_attempted = [this, &host](std::uint64_t key) {
        if (progress_.actions.size() >= PausedTask::max_actions)
            throw std::runtime_error("Action limit reached for this task. Inspect the workspace before starting a new task.");
        worked_ = true;
        progress_.actions.push_back(key);
        // Persist intent before entering a potentially mutating handler, including its approval dialog.
        // 在进入可能产生副作用的处理器及其审批对话框前，先持久化操作意图。
        checkpoint();
        if (host.action_attempted) host.action_attempted(key);
    };
    observed.workers_updated = [this, &host](const std::vector<WorkerProgress>& workers) {
        worked_ = true;
        progress_.workers = workers;
        // A private draft only exists in this process. Its report cannot prove that files changed.
        // 私有草稿仅存在于当前进程中，报告不能证明文件已经完成修改。
        for (auto& worker : progress_.workers)
            if (worker.status == "staged") worker.report.clear();
        checkpoint();
        if (host.workers_updated) host.workers_updated(workers);
    };
    observed.plan_updated = [this, notify = std::move(observed.plan_updated)](const TaskPlan& plan) {
        progress_.plan = plan;
        // Commit the accepted plan with its answer and checkpoint, never as a paused draft.
        // 已验收的计划随答复和检查点一起提交，不再单独发布为暂停草稿。
        if (!result_.worker_merge || !result_.worker_merge->accepted) checkpoint();
        notify(plan);
    };
    observed.tool_finished = [this, notify = std::move(observed.tool_finished)](
            std::size_t step, const ToolCall& call, const ToolResult& tool) {
        worked_ = true;
        if (tool.failed) ++progress_.failed;
        else if (!tool.reused) ++progress_.succeeded;
        if (call.name != "update_plan") progress_.plan.record(tool.failed, tool.reused);
        notify(step, call, tool);
        if (state_.requires_resume)
            throw std::runtime_error("Session sync uncertain. Stopped after the current tool.");
        counts_changed_ = true;
    };
}

void TaskRecovery::finish(TaskMode mode, bool interrupted) {
    if (result_.durable) {
        for (const auto& worker : progress_.workers) {
            auto& status = result_.workers.emplace_back(worker);
            if (result_.worker_merge && result_.worker_merge->accepted && status.status == "staged")
                status.status = "completed";
        }
        if (result_.answered()) state_.session.discard_pause();
    }
    if (result_.answered() || state_.requires_resume || progress_.question.empty()) return;
    if (!saved_ && (!worked_ || !(interrupted || mode == TaskMode::Continue || mode == TaskMode::Approve))) return;
    if (!progress_.durable && state_.session.paused() && state_.session.paused()->durable) return;
    state_.session.pause(std::move(progress_));
    if (mode == TaskMode::Approve) state_.session.await_approval(false);
    result_.task_paused = true;
}

} // namespace mint（命名空间结束）
