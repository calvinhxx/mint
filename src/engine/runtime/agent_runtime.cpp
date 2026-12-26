#include "runtime/agent_runtime.h"
#include "core/cancellation.h"
#include "monitor.h"
#include "operation.h"
#include "task_recovery.h"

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
    change_provider(std::move(models), std::move(storage), false);
}

void AgentRuntime::switch_provider_preserving_chat(ModelRouter models, std::unique_ptr<SessionRepository> storage) {
    change_provider(std::move(models), std::move(storage), true);
}

void AgentRuntime::change_provider(ModelRouter models, std::unique_ptr<SessionRepository> storage, bool keep_chat) {
    const RuntimeOperation operation(busy_);
    if (!storage || bool(models.child()) != bool(models_.child()) ||
        bool(models.second_child()) != bool(models_.second_child()))
        throw std::invalid_argument("Provider changes require a session store and unchanged worker slots.");
    if (state_.requires_resume || state_.undo || state_.has_interrupted_edits())
        throw std::runtime_error("Resolve the active session before changing providers.");
    if (!keep_chat && has_unsaved_conversation())
        throw std::runtime_error("Changing providers starts a fresh chat. Use /save NAME or /new first.");
    if (!state_.name.empty()) repository().check_current(state_);
    models.preflight();

    // Carry the chat only on explicit request. Persisted identity and pending actions belong to the old route.
    // 仅按明确请求携带对话。磁盘会话标识和待执行动作仍属于原服务商。
    ConversationState next;
    if (keep_chat) {
        next.session = std::move(state_.session);
        next.session.discard_pause();
    } else if (checkpoints_) {
        checkpoints_->clear();
    }
    reset_conversation(std::move(next));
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
    result.session = state_.name;
    monitor_->begin({options.step_limit(max_steps()), agent_.config().max_calls}, run_usage_.remaining_nano_usd());
    std::unique_ptr<EditJournal> journal;
    bool started = false;
    TaskRecovery recovery(state_, storage_.get(), result);
    bool interrupted = false;
    try {
        check_cancelled(options.cancelled);
        if (question.find_first_not_of(" \t\r\n") == std::string::npos)
            throw std::invalid_argument("Empty prompt.");
        // Reject stale snapshots before any provider can reserve or send a request.
        // 在服务预留额度或发送请求前，拒绝使用过期快照。
        if (!state_.name.empty()) repository().check_current(state_);
        recovery.begin(question, agent_.config(), turn_options);
        if (checkpoints_) {
            if (!state_.name.empty()) journal = repository().edit_journal(state_);
            checkpoints_->begin_turn(journal.get());
            started = true;
        }
        auto observed = monitor_->observe(events, agent_, options, turn_options.task_board.get());
        recovery.observe(observed, events);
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
    } catch (const PublicationUncertain& error) {
        result.publication_uncertain = true;
        result.error = error.what();
    } catch (const std::exception& error) {
        result.error = error.what();
    } catch (...) {
        result.error = "Unknown turn failure.";
    }
    recovery.finish(options.mode, interrupted);
    // Drain failed workers to the host callbacks, never back into the worker event buffer.
    // 失败的工作线程事件只能投递给宿主，不能写回工作线程的事件缓冲区。
    finish_turn(result, options, started);
    result.requires_resume = state_.requires_resume;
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
        result.save_failed = true;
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
        if (last_usage_) last_usage_->step_limit = options.step_limit(max_steps());
        if (checkpoint_started) {
            completion.checkpoint = false;
            result.file_report = checkpoints_->finish_turn();
            result.checkpoint_id = checkpoints_->completed_checkpoint();
            if (result.answered()) state_.session.link_checkpoint(result.checkpoint_id);
        }
        if (state_.requires_resume) return;
        if (result.answered()) compact_after_turn(options);
        if (!state_.name.empty() && (result.answered() || result.task_paused || (checkpoints_ && checkpoints_->dirty()))) {
            persist(state_.name);
            result.saved_revision = state_.revision;
        }
    } catch (const std::exception& error) {
        failed(error.what());
    } catch (...) {
        failed("Unknown turn finalization failure.");
    }
}

} // namespace mint（命名空间结束）
