#include "core/session.h"
#include "core/hash.h"
#include "core/text.h"

#include <algorithm>
#include <stdexcept>

namespace mint {

bool valid_worker_progress(const std::vector<WorkerProgress>& workers) noexcept {
    if (workers.size() > PausedTask::max_workers) return false;
    const auto valid_text = [](const std::string& value, std::size_t limit) {
        return value.size() <= limit && value.find_first_not_of(" \t\r\n") != value.npos &&
               is_text(value) && !unsafe_display(value);
    };
    for (auto it = workers.begin(); it != workers.end(); ++it) {
        const auto& w = *it;
        if (w.agent.empty() ? w.profile_key.value_or(0) > 1 : !w.profile_key || !valid_identifier(w.agent))
            return false;
        if (!valid_task_owner(w.id) || !valid_text(w.task, 2048) ||
            std::find_if(workers.begin(), it, [&](const auto& prev) { return prev.id == w.id; }) != it ||
            w.attempts > 1'000'000 || w.requests > 6 * w.attempts || w.calls > 12 * w.attempts)
            return false;
        if (w.status != "pending" && w.status != "running" && w.status != "completed" &&
            w.status != "staged" && w.status != "cancelled" && w.status != "failed") return false;
        if ((w.status == "pending") != (w.attempts == 0)) return false;
        if (w.status == "staged" && !w.requests) return false;
        if (w.status == "completed" ? (!w.requests || !valid_text(w.report, 4096)) : !w.report.empty())
            return false;
        // Only earlier workers may be prerequisites. A cycle cannot enter a saved snapshot.
        // 仅允许依赖已声明的前序任务，保存的快照中不能形成环。
        if (w.depends_on.size() >= PausedTask::max_workers) return false;
        for (auto d = w.depends_on.begin(); d != w.depends_on.end(); ++d) {
            if (std::find(w.depends_on.begin(), d, *d) != d) return false;
            const auto prior = std::find_if(workers.begin(), it, [&](const auto& prev) { return prev.id == *d; });
            if (prior == it || (w.status != "pending" && !prior->attempts)) return false;
            if (w.status == "completed" && prior->status != "completed") return false;
            if (w.status == "running" && prior->status != "completed" && prior->status != "staged") return false;
        }
    }
    return true;
}

// Identify the reviewed pair even when compaction or unrelated turns move it in history.
// 即使压缩或无关轮次改变了问答位置，仍可定位已审阅的提案。
std::uint64_t Session::proposal_key(std::size_t exchange) const {
    const auto& question = history_.at(2 * exchange).content;
    const auto& proposal = history_.at(2 * exchange + 1).content;
    return fnv1a_64(std::to_string(question.size()) + ":" + question + proposal);
}

const TaskPlan& Session::plan() const {
    static const TaskPlan empty;
    return plans_.empty() ? empty : plans_.back().value;
}

void Session::set_plan(TaskPlan plan) {
    const auto exchange = history_.size() / 2;
    if (!plans_.empty() && plans_.back().exchange == exchange) {
        plans_.back().value = std::move(plan);
        return;
    }
    if (plans_.empty() && plan.empty()) return;
    plans_.push_back({exchange, std::move(plan)});
    if (plans_.size() > max_plan_revisions) plans_.erase(plans_.begin());
}

void Session::link_checkpoint(std::size_t id) {
    if (!id || checkpoint_ids_.empty()) return;
    for (auto& existing : checkpoint_ids_)
        if (existing == id) existing = 0;
    checkpoint_ids_.back() = id;
}

std::span<const ToolTrace> Session::tool_traces(std::size_t exchange) const {
    return tool_traces_.at(exchange);
}

void Session::remember(std::string question, std::string answer, std::vector<ToolTrace> traces) {
    Message user{"user", std::move(question)}, assistant{"assistant", std::move(answer)};
    if (traces.size() > max_traces_per_exchange) traces.resize(max_traces_per_exchange);
    for (auto& trace : traces) {
        if (trace.summary.size() > max_trace_summary_bytes)
            trace.summary = truncate_utf8(trace.summary, max_trace_summary_bytes);
    }
    if (checkpoint_ids_.capacity() == checkpoint_ids_.size())
        checkpoint_ids_.reserve(2 * checkpoint_ids_.size() + 1);
    if (tool_traces_.capacity() == tool_traces_.size())
        tool_traces_.reserve(2 * tool_traces_.size() + 1);
    if (history_.capacity() - history_.size() < 2)
        history_.reserve(history_.size() * 2 + 2);
    // Archive before the non-throwing moves so a failed summary leaves a savable history.
    // 在不会抛错的移动前归档，摘要失败时历史仍可保存。
    if (history_.size() == 2 * max_exchanges) archive(max_exchanges / 2);
    history_.push_back(std::move(user));
    history_.push_back(std::move(assistant));
    checkpoint_ids_.push_back(0);
    tool_traces_.push_back(std::move(traces));
    awaiting_approval_ = false;
}

std::size_t Session::rewind(std::size_t exchanges) {
    if (!exchanges) throw std::invalid_argument("Rewind count must be at least 1.");
    const auto available = history_.size() / 2;
    if (!available) throw std::runtime_error("No conversation history to rewind.");
    if (exchanges > available) {
        throw std::runtime_error("Cannot rewind " + std::to_string(exchanges) +
                                 " exchange(s); only " + std::to_string(available) + " retained.");
    }
    checkpoint_ids_.resize(available - exchanges);
    tool_traces_.resize(available - exchanges);
    history_.erase(history_.end() - static_cast<std::ptrdiff_t>(2 * exchanges), history_.end());
    // Restore only plans whose source exchange survived. Never restore a past approval.
    // 只恢复来源轮次仍保留的计划，绝不恢复过去的授权。
    while (!plans_.empty() && (history_.empty() || plans_.back().exchange > available - exchanges))
        plans_.pop_back();
    awaiting_approval_ = false;
    paused_.reset();
    return history_.size() / 2;
}

void Session::archive(std::size_t exchanges) {
    if (!exchanges) return;
    if (exchanges >= history_.size() / 2) throw std::invalid_argument("Keep the latest exchange.");
    auto next = summary_;
    next.add_exchanges(std::span(history_).first(2 * exchanges));
    summary_ = std::move(next);
    // Keep the last archived plan as the baseline for the remaining exchanges.
    // 将最后一份已归档的计划保留为剩余问答的基线。
    while (plans_.size() > 1 && plans_[1].exchange <= exchanges) plans_.erase(plans_.begin());
    for (auto& revision : plans_)
        revision.exchange = revision.exchange > exchanges ? revision.exchange - exchanges : 0;
    checkpoint_ids_.erase(checkpoint_ids_.begin(), checkpoint_ids_.begin() + static_cast<std::ptrdiff_t>(exchanges));
    tool_traces_.erase(tool_traces_.begin(), tool_traces_.begin() + static_cast<std::ptrdiff_t>(exchanges));
    history_.erase(history_.begin(), history_.begin() + static_cast<std::ptrdiff_t>(2 * exchanges));
}

std::size_t storage_archive_count(std::span<const Message> history) {
    // Leave headroom below the 4 MiB snapshot limit for plan, excerpts and metadata.
    // 在 4 MiB 存档上限内为计划、摘录和元数据留出空间。
    constexpr std::size_t high = 3 * 1024 * 1024;
    constexpr std::size_t low = 2 * 1024 * 1024;
    std::size_t upper_bound = 0;
    for (const auto& message : history) upper_bound += 32 + 6 * message.content.size();
    if (upper_bound <= high) return 0;
    std::size_t bytes = 0;
    std::size_t keep = 0;
    for (auto i = history.size(); i >= 2; i -= 2) {
        for (const auto& message : history.subspan(i - 2, 2)) {
            bytes += 32;
            for (char c : message.content)
                bytes += static_cast<unsigned char>(c) < 32 ? 6u : (c == '"' || c == '\\' ? 2u : 1u);
        }
        if (bytes <= low || !keep) ++keep;
        if (bytes > high) return history.size() / 2 - keep;
    }
    return 0;
}

} // namespace mint（命名空间结束）
