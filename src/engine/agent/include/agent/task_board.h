#pragma once

#include <cstddef>
#include <mutex>
#include <string>
#include <vector>

namespace mint {

enum class TaskState { Running, Completed, Cancelled, Failed };

struct CoordinatedTask {
    std::size_t id = 0;
    std::string owner;
    std::string label;
    TaskState state = TaskState::Running;
    bool external = false;
    std::size_t requests = 0;
    std::size_t calls = 0;
    bool charged = false;
};

// Coordinates delegated task ownership, targeted cancellation and once-only accounting.
// 协调委派任务的所有权、单任务取消和一次性用量记账。
class TaskBoard {
public:
    void claim(std::size_t id, std::string owner, std::string label, bool external = false);
    bool cancel_task(std::size_t id);
    bool is_cancelled(std::size_t id) const;
    // Record terminal state and charge counts at most once per task.
    // 每个任务最多记录一次终态和用量计数，避免重复记账。
    bool finish(std::size_t id, TaskState state, std::size_t requests, std::size_t calls);
    std::vector<CoordinatedTask> snapshot() const;

private:
    struct Entry {
        CoordinatedTask info;
        bool cancelled = false;
    };

    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
};

} // namespace mint（命名空间结束）
