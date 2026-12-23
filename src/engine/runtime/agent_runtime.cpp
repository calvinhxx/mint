#include "runtime/agent_runtime.h"
#include "core/cancellation.h"
#include "monitor.h"
#include "operation.h"

#include <functional>
#include <stdexcept>
#include <utility>

namespace mint {

AgentRuntime::AgentRuntime(ToolRegistry tools, ModelRouter models, AgentConfig config,
                           std::unique_ptr<SessionRepository> storage, AgentBackends backends,
                           std::optional<std::uint64_t> run_limit_nano_usd, std::shared_ptr<Checkpoints> checkpoints)
    : models_(std::move(models)), monitor_(std::make_unique<Monitor>(models_)),
      agent_(std::move(tools), std::ref(*monitor_), {}, std::move(config), std::move(backends)),
      storage_(std::move(storage)), checkpoints_(std::move(checkpoints)),
      run_usage_{.limit_nano_usd = run_limit_nano_usd} {
    if (!agent_.config().delegation) return;
    // Provider slots are compact. A mixed pair shares one native route, in either launch order.
    // 仅原生后端占用模型槽位。混合委派无论启动顺序如何都只需一条原生路由。
    const auto slots = agent_.config().parallel_subagents ? 2u : 1u;
    unsigned native = 0;
    for (unsigned id = 1; id <= slots; ++id)
        if (!agent_.external_backend(id)) ++native;
    if ((native && !models_.child()) || (native == 2 && !models_.second_child()))
        throw std::invalid_argument("Each native subagent slot requires a provider.");
    if (native < slots && (models_.second_child() || (!native && models_.child())))
        throw std::invalid_argument("External backends must not have a Mint subagent provider.");
}

AgentRuntime::~AgentRuntime() = default;

EventBus::Subscription AgentRuntime::subscribe(EventBus::Listener listener) {
    return monitor_->bus.subscribe(std::move(listener));
}

void AgentRuntime::replace_models(ModelRouter models) {
    const RuntimeOperation operation(busy_);
    if (!models_.same_routes(models))
        throw std::invalid_argument("Cannot change provider protocols, endpoints or slots during a conversation.");
    models_ = std::move(models);
}

void AgentRuntime::start_provider_chat(ModelRouter models, std::unique_ptr<SessionRepository> storage) {
    const RuntimeOperation operation(busy_);
    if (!storage || bool(models.child()) != bool(models_.child()) ||
        bool(models.second_child()) != bool(models_.second_child()))
        throw std::invalid_argument("Provider changes require a session store and unchanged worker slots.");
    if (state_.requires_resume || state_.undo || state_.has_interrupted_edits())
        throw std::runtime_error("Resolve the active session before changing providers.");
    if (has_unsaved_conversation())
        throw std::runtime_error("Changing providers starts a fresh chat. Use /save NAME or /new first.");
    if (!state_.name.empty()) repository().check_current(state_);
    models.preflight();
    if (checkpoints_) checkpoints_->clear();
    reset_conversation({});
    storage_ = std::move(storage);
    models_ = std::move(models);
}

std::vector<CoordinatedTask> AgentRuntime::active_tasks() const {
    const std::lock_guard lock(board_mutex_);
    return task_board_ ? task_board_->snapshot() : std::vector<CoordinatedTask>{};
}

bool AgentRuntime::cancel_task(std::size_t id) {
    const std::lock_guard lock(board_mutex_);
    return task_board_ ? task_board_->cancel_task(id) : false;
}

TurnResult AgentRuntime::ask(std::string question, const TurnOptions& options, const AgentEvents& events) {
    const RuntimeOperation operation(busy_);
    auto turn_options = options;
    turn_options.on_retry = [this, &options](InferenceRetry event, std::size_t child, bool buffered) {
        monitor_->retry(event, child, buffered, options);
    };
    if (agent_.config().delegation && !options.task_board)
        turn_options.task_board = std::make_shared<TaskBoard>();
    turn_options.request_estimate = [this] { return models_.request_estimate(); };
    {
        const std::lock_guard lock(board_mutex_);
        task_board_ = turn_options.task_board;
    }
    TurnResult result;
    monitor_->begin(agent_.config(), run_usage_.remaining_nano_usd());
    std::unique_ptr<EditJournal> journal;
    bool started = false;
    PausedTask progress;
    bool worked = false;
    bool interrupted = false;
    const bool continuing = options.mode == TaskMode::Continue;
    try {
        check_cancelled(options.cancelled);
        if (question.find_first_not_of(" \t\r\n") == std::string::npos)
            throw std::invalid_argument("Empty prompt.");
        // Reject stale snapshots before any provider can reserve or send a request.
        // 在服务预留额度或发送请求前，拒绝使用过期快照。
        if (!state_.name.empty()) repository().check_current(state_);
        progress.plan_only = options.plan_only(state_.session);
        const auto& check = agent_.config().verification;
        if (check && !progress.plan_only)
            progress.verification = ToolRegistry::action_id(check->name, check->arguments);
        if (continuing) {
            const auto& paused = state_.session.paused();
            if (!paused) throw std::runtime_error("No interrupted task.");
            if (paused->verification && paused->verification != progress.verification)
                throw std::runtime_error("Resume with the original verification command.");
            const auto verification = progress.verification;
            progress = *paused;
            progress.verification = verification;
        } else {
            const auto& input = options.recovery_prompt ? *options.recovery_prompt : question;
            if (input.size() <= PausedTask::max_question) progress.question = input;
            if (options.mode == TaskMode::Approve && !state_.session.history().empty()) {
                progress.proposal = state_.session.proposal_key(state_.session.history().size() / 2 - 1);
                progress.plan = state_.session.plan();
            }
        }
        if (checkpoints_) {
            if (!state_.name.empty()) journal = repository().edit_journal(state_);
            checkpoints_->begin_turn(journal.get());
            started = true;
        }
        auto observed = monitor_->observe(events, agent_, options, turn_options.task_board.get());
        observed.guidance_received = [&](std::string_view text) {
            // A truncated recovery prompt might restart an outdated task. Keep all updates or none.
            // 恢复问题一旦截断，可能重新启动过期任务。必须保留全部指引，否则禁用本轮恢复。
            worked = true;
            if (!progress.question.empty()) {
                if (text.size() <= PausedTask::max_question - progress.question.size()) progress.question += text;
                else progress.question.clear();
            }
            if (events.guidance_received) events.guidance_received(text);
        };
        observed.action_attempted = [&](std::uint64_t key) {
            if (progress.actions.size() >= PausedTask::max_actions)
                throw std::runtime_error("Action limit reached for this task. Inspect the workspace before starting a new task.");
            worked = true;
            progress.actions.push_back(key);
            if (events.action_attempted) events.action_attempted(key);
        };
        observed.plan_updated = [&, notify = std::move(observed.plan_updated)](const TaskPlan& plan) {
            progress.plan = plan;
            notify(plan);
        };
        observed.tool_finished = [&, notify = std::move(observed.tool_finished)](
                std::size_t step, const ToolCall& call, const ToolResult& tool) {
            worked = true;
            if (tool.failed) ++progress.failed;
            else if (!tool.reused) ++progress.succeeded;
            if (call.name != "update_plan") progress.plan.record(tool.failed, tool.reused);
            notify(step, call, tool);
            // A visible but unsynced session revision must be reopened before doing any more work.
            // 会话版本已可见但同步未确认时，必须先重新加载才能继续。
            if (state_.requires_resume)
                throw std::runtime_error("Session sync uncertain. Stopped after the current tool.");
        };
        result.answer = agent_.ask(state_.session, std::move(question), turn_options, observed);
        result.status = TurnStatus::Completed;
    } catch (const Cancelled& error) {
        interrupted = true;
        result.status = TurnStatus::Cancelled;
        result.error = error.what();
    } catch (const ProviderConnectionError& error) {
        interrupted = true;
        result.connection_failed = true;
        result.error = error.what();
    } catch (const ProviderUnavailable& error) {
        interrupted = true;
        result.error = error.what();
    } catch (const BudgetExceeded& error) {
        interrupted = true;
        result.error = error.what();
    } catch (const TaskStalled& error) {
        interrupted = true;
        result.error = error.what();
    } catch (const std::exception& error) {
        result.error = error.what();
    } catch (...) {
        result.error = "Unknown turn failure.";
    }
    if (!result.answered() && worked && !state_.requires_resume && !progress.question.empty() &&
        (interrupted || continuing || options.mode == TaskMode::Approve)) {
        state_.session.pause(std::move(progress));
        if (options.mode == TaskMode::Approve) state_.session.await_approval(false);
        result.task_paused = true;
    }
    // Drain failed workers to the host callbacks, never back into the worker event buffer.
    // 失败的工作线程事件只能投递给宿主，不能写回工作线程的事件缓冲区。
    finish_turn(result, options, started);
    return result;
}

void AgentRuntime::finish_turn(TurnResult& result, const TurnOptions& options, bool checkpoint_started) {
    // Install cleanup before draining workers. A journal must never outlive its active turn.
    // 在收集工作线程事件前安装清理逻辑，确保轮次退出时不再引用日志。
    last_usage_.reset();
    struct Completion {
        AgentRuntime& runtime;
        TurnResult& result;
        bool checkpoint;
        ~Completion() {
            if (checkpoint) {
                try { runtime.checkpoints_->finish_turn(); } catch (...) {}
            }
            const auto& usage = runtime.last_usage_;
            const auto charged = usage ? usage->budget.snapshot() : runtime.models_.budget_snapshot();
            runtime.run_usage_.budget += charged;
            if (usage) runtime.run_usage_.summaries += usage->budget.summary_snapshot();
            result.external = runtime.monitor_->external;
            result.observer_errors = runtime.monitor_->finish(result.status, charged);
        }
    } completion{*this, result, checkpoint_started};

    const auto failed = [&](std::string message) {
        const bool named = !state_.name.empty();
        if (!state_.requires_resume) detach();
        if (result.answered()) {
            result.status = TurnStatus::SaveFailed;
            result.error = std::move(message);
        } else {
            result.file_report += "Checkpoint not saved. " + message + "\n";
            if (named && !state_.requires_resume) result.file_report += "Autosave off. Use /save with a new name.\n";
        }
    };
    try {
        monitor_->flush_workers(options);
        last_usage_ = models_.take_usage();
        if (checkpoint_started) {
            completion.checkpoint = false;
            result.file_report = checkpoints_->finish_turn();
            if (result.answered()) state_.session.link_checkpoint(checkpoints_->completed_checkpoint());
        }
        if (state_.requires_resume) return;
        if (result.answered()) compact_after_turn(options);
        if (!state_.name.empty() && (result.answered() || result.task_paused || (checkpoints_ && checkpoints_->dirty())))
            persist(state_.name);
    } catch (const std::exception& error) {
        failed(error.what());
    } catch (...) {
        failed("Unknown turn finalization failure.");
    }
}

} // namespace mint（命名空间结束）
