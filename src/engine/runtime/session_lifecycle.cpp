#include "runtime/agent_runtime.h"
#include "core/cancellation.h"
#include "operation.h"

#include <stdexcept>
#include <utility>

namespace mint {

const SessionRepository& AgentRuntime::repository() const {
    if (!storage_) throw std::logic_error("Session storage is unavailable.");
    return *storage_;
}

bool AgentRuntime::has_unsaved_conversation() const {
    const auto& chat = state_.session;
    return state_.name.empty() && (!chat.history().empty() || !chat.plan().empty() || chat.paused() ||
                                   chat.summary().exchanges() || (checkpoints_ && !checkpoints_->empty()));
}

bool AgentRuntime::open(const std::string& name, bool allow_new, RecoveredUndo* undo) {
    const RuntimeOperation operation(busy_);
    if (has_unsaved_conversation())
        throw std::runtime_error("Save or clear the current conversation before switching.");
    auto next = repository().open(name, allow_new);
    const bool interrupted = next.has_interrupted_edits() || next.undo.has_value();
    RecoveredUndo result;
    if (next.undo) {
        if (!checkpoints_) throw std::runtime_error("This session requires undo recovery.");
        const auto update = repository().checkpoint_update(next, name);
        auto archive = checkpoints_->recover_undo(repository().load_checkpoints(next), *next.undo);
        result = archive.recovered_undo(*next.undo);
        // Only the checkpoint stack is changed here. A new approval is required to continue.
        // 此处只调整检查点栈。继续处理工作区文件前必须重新取得批准。
        update->publish(archive);
        checkpoints_->restore(std::move(archive));
    } else if (interrupted) {
        if (!checkpoints_) throw std::runtime_error("This session requires checkpoint recovery.");
        auto turn = repository().load_interrupted(next);
        auto archive = checkpoints_->recover(repository().load_checkpoints(next), std::move(turn));
        // A second recovering process can only publish if its revision still matches.
        // 其他恢复进程只有在会话版本仍然匹配时才能发布。
        repository().checkpoint_update(next, name)->publish(archive);
        checkpoints_->restore(std::move(archive));
    } else if (checkpoints_) {
        if (!next.has_checkpoints()) checkpoints_->clear();
        else checkpoints_->restore(repository().load_checkpoints(next));
    }
    reset_conversation(std::move(next));
    if (undo) *undo = result;
    return interrupted;
}

void AgentRuntime::persist(std::string name) {
    if (checkpoints_ && (checkpoints_->dirty() || (state_.name != name && !checkpoints_->empty()))) {
        const auto update = repository().checkpoint_update(state_, std::move(name));
        update->publish(checkpoints_->archive());
        checkpoints_->saved();
    } else repository().save(state_, std::move(name));
}

void AgentRuntime::detach() {
    state_.name.clear();
    state_.revision = 0;
    state_.metadata.reset();
    state_.requires_resume = false;
    state_.undo.reset();
}

void AgentRuntime::save(std::string name) {
    const RuntimeOperation operation(busy_);
    persist(std::move(name));
}

void AgentRuntime::fork_session(std::string name, std::size_t rewind_count) {
    const RuntimeOperation operation(busy_);
    if (name.empty() || name == state_.name)
        throw std::runtime_error("Specify a new session name for /fork.");
    if (state_.requires_resume || state_.undo || state_.has_interrupted_edits())
        throw std::runtime_error("Resolve the active session state before forking.");
    const auto prior = state_;
    const std::string provenance = !prior.name.empty()
                                       ? prior.name + "@r" + std::to_string(prior.revision)
                                       : "anonymous";
    // Save provenance onto the new branch without changing run_usage_.
    // 将来源记录写入新分支，不重复累计或重置进程预算。
    state_.forked_from = provenance;
    try {
        if (rewind_count) state_.session.rewind(rewind_count);
        persist(std::move(name));
        if (rewind_count) last_usage_.reset();
    } catch (...) {
        state_ = prior;
        throw;
    }
}

bool AgentRuntime::remove_session(const std::string& name) {
    const RuntimeOperation operation(busy_);
    if (!state_.name.empty() && state_.name == name)
        throw std::runtime_error("Switch away with /new before deleting the active session.");
    return repository().remove(name);
}

std::string AgentRuntime::undo(std::size_t id, const std::function<bool(std::string_view)>& approve,
                               const std::function<bool()>& cancelled, const UndoOptions& options) {
    const RuntimeOperation operation(busy_);
    if (!checkpoints_ || !approve) throw std::runtime_error("Undo requires local approval.");
    if (!state_.name.empty()) repository().check_current(state_);
    std::unique_ptr<CheckpointUpdate> update;
    RecordUndo record;
    if (!state_.name.empty()) record = [&](const UndoProgress& progress) {
        if (!update) throw std::logic_error("Missing undo approval.");
        update->record(progress);
    };
    const auto confirm = [&](std::string_view preview) {
        if (!approve(preview)) return false;
        // Recheck the revision after the user has decided and before the first filesystem mutation.
        // 用户确认后、首次变动文件前，再次核对会话版本。
        if (!state_.name.empty()) update = repository().checkpoint_update(state_, state_.name);
        return true;
    };
    const auto finish = [&] {
        if (!update || state_.requires_resume) return;
        if (!checkpoints_->dirty() && (!state_.undo || update->abandon_intent())) return;
        update->publish(checkpoints_->archive());
        checkpoints_->saved();
    };
    std::string report;
    try {
        report = checkpoints_->undo(id, confirm, cancelled, record, options);
    } catch (const Cancelled&) {
        try { finish(); }
        catch (...) { if (!state_.requires_resume) detach(); throw; }
        throw;
    } catch (const std::exception& error) {
        if (!state_.requires_resume) throw;
        report = std::string("Undo stopped. ") + error.what() + "\n";
    }
    try {
        finish();
    } catch (const std::exception& error) {
        if (!state_.requires_resume) {
            detach();
            report += std::string("Checkpoint update not saved. ") + error.what() +
                      "\nAutosave off. Use /save with a new name.\n";
        } else report += std::string(error.what()) + "\n";
    }
    if (state_.requires_resume) report += "Autosave paused. Run /resume " + state_.name + " before continuing.\n";
    return report;
}

void AgentRuntime::clear() {
    const RuntimeOperation operation(busy_);
    if (checkpoints_) checkpoints_->clear();
    reset_conversation({});
}

std::size_t AgentRuntime::rewind(std::size_t exchanges) {
    const RuntimeOperation operation(busy_);
    auto next = state_;
    const auto remaining = next.session.rewind(exchanges);
    commit_session_change(std::move(next));
    last_usage_.reset();
    return remaining;
}

void AgentRuntime::set_session_title(std::string title) {
    const RuntimeOperation operation(busy_);
    if (state_.name.empty() || !state_.revision)
        throw std::runtime_error("Save the conversation first with /save NAME.");
    if (!ConversationState::valid_title(title))
        throw std::runtime_error("Use a single-line title of up to 160 UTF-8 bytes.");
    if (title == state_.title) return;
    auto next = state_;
    next.title = std::move(title);
    commit_session_change(std::move(next));
}

void AgentRuntime::archive_through(std::size_t exchanges) {
    const RuntimeOperation operation(busy_);
    auto next = state_;
    next.session.archive(exchanges);
    commit_session_change(std::move(next));
    last_usage_.reset();
}

void AgentRuntime::reset_conversation(ConversationState next) {
    {
        const std::lock_guard lock(board_mutex_);
        task_board_.reset();
    }
    state_ = std::move(next);
    last_usage_.reset();
}

void AgentRuntime::commit_session_change(ConversationState next) {
    // Keep the original conversation if another writer wins the revision check.
    // 若其他写入方已更新版本，保留原有会话。
    try {
        if (!next.name.empty()) repository().save(next, next.name);
    } catch (...) {
        if (next.requires_resume) state_ = std::move(next);
        throw;
    }
    state_ = std::move(next);
}

bool AgentRuntime::clear_plan() {
    const RuntimeOperation operation(busy_);
    if (state_.session.plan().empty() && !state_.session.awaiting_approval()) return false;
    auto next = state_;
    next.session.clear_plans();
    next.session.await_approval(false);
    commit_session_change(std::move(next));
    return true;
}

void AgentRuntime::dismiss_proposal() {
    const RuntimeOperation operation(busy_);
    if (!state_.session.awaiting_approval()) return;
    auto next = state_;
    next.session.await_approval(false);
    commit_session_change(std::move(next));
}

void AgentRuntime::discard_paused_task() {
    const RuntimeOperation operation(busy_);
    auto next = state_;
    next.session.discard_pause();
    commit_session_change(std::move(next));
}

bool AgentRuntime::clear_summary() {
    const RuntimeOperation operation(busy_);
    if (!state_.session.summary().exchanges()) return false;
    auto next = state_;
    next.session.set_summary({});
    commit_session_change(std::move(next));
    return true;
}

} // namespace mint（命名空间结束）
