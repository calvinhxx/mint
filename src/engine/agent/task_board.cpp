#include "agent/task_board.h"
#include "core/plan.h"
#include "core/text.h"

#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace mint {
namespace {

std::string sanitize_label(std::string_view raw) {
    auto text = clean_output(raw);
    for (char& ch : text) {
        if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
    }
    if (text.size() > 160) {
        std::size_t end = 160;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0u) == 0x80u) --end;
        text.resize(end);
    }
    return text;
}

} // namespace（匿名命名空间）

void TaskBoard::claim(std::size_t id, std::string owner, std::string label, bool external) {
    if (id == 0) throw std::invalid_argument("Task ID must be non-zero.");
    if (!valid_task_owner(owner)) throw std::invalid_argument("Invalid task owner.");
    const std::lock_guard lock(mutex_);
    for (const auto& entry : entries_) {
        if (entry.info.id == id)
            throw std::invalid_argument("Duplicate coordinated task ID.");
        if (entry.info.state == TaskState::Running && entry.info.owner == owner)
            throw std::invalid_argument("Duplicate active task owner.");
    }
    entries_.push_back({CoordinatedTask{
        .id = id,
        .owner = std::move(owner),
        .label = sanitize_label(label),
        .state = TaskState::Running,
        .external = external,
    }, false});
}

bool TaskBoard::cancel_task(std::size_t id) {
    const std::lock_guard lock(mutex_);
    const auto it = std::find_if(entries_.begin(), entries_.end(),
                                 [id](const Entry& entry) { return entry.info.id == id; });
    if (it == entries_.end() || it->info.state != TaskState::Running) return false;
    it->cancelled = true;
    return true;
}

bool TaskBoard::is_cancelled(std::size_t id) const {
    const std::lock_guard lock(mutex_);
    const auto it = std::find_if(entries_.begin(), entries_.end(),
                                 [id](const Entry& entry) { return entry.info.id == id; });
    return it != entries_.end() && it->cancelled;
}

bool TaskBoard::finish(std::size_t id, TaskState state, std::size_t requests, std::size_t calls) {
    const std::lock_guard lock(mutex_);
    const auto it = std::find_if(entries_.begin(), entries_.end(),
                                 [id](const Entry& entry) { return entry.info.id == id; });
    if (it == entries_.end() || it->info.charged) return false;
    it->info.state = it->cancelled && state == TaskState::Completed ? TaskState::Cancelled : state;
    it->info.requests = requests;
    it->info.calls = calls;
    it->info.charged = true;
    return true;
}

std::vector<CoordinatedTask> TaskBoard::snapshot() const {
    const std::lock_guard lock(mutex_);
    std::vector<CoordinatedTask> out;
    out.reserve(entries_.size());
    for (const auto& entry : entries_) out.push_back(entry.info);
    return out;
}

} // namespace mint（命名空间结束）
