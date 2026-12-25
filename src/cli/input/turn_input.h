#pragma once

#include "agent/task_board.h"
#include "cli/console.h"
#include "core/cancellation.h"

#include <charconv>
#include <chrono>
#include <deque>
#include <thread>
#include <utility>

namespace mint {

// Poll on the terminal owner only. No reader thread can compete with a permission dialog.
// 只由终端所属线程轮询，避免读取线程与审批对话框争用输入。
class TurnInput {
public:
    explicit TurnInput(std::deque<std::string>& pending, ChatScreen* screen = nullptr, TaskBoard* tasks = nullptr)
        : pending_(pending), screen_(screen), tasks_(tasks) {}

    bool poll(bool force = false) {
        if (std::this_thread::get_id() != owner_) return false;
        const auto now = Clock::now();
        if (cancelled_ || (!force && now < next_)) return cancelled_;
        next_ = now + std::chrono::milliseconds(40);
        for (unsigned n = 0; n < 16; ++n) {
            auto line = console::pending_line();
            if (screen_) screen_->refresh_input(pending_.size(), paused_, !guidance_.empty());
            if (!line) break;
            if (*line == "/cancel") {
                cancelled_ = true;
                return true;
            }
            if (*line == "/tasks") {
                console::print(stderr, task_status());
            } else if (line->starts_with("/cancel ") || line->starts_with("/cancel\t")) {
                cancel_worker(std::string_view(*line).substr(7));
            } else if (*line == "/pause") {
                paused_ = true;
                console::print(stderr, "\nPause requested before the next action. /go resumes.\n");
            } else if (*line == "/go") {
                paused_ = false;
                console::print(stderr, "\nResumed.\n");
            } else if (*line == "/drop") {
                pending_.clear();
                console::print(stderr, "\nQueue cleared.\n");
            } else if (line->starts_with("/steer ") && line->find_first_not_of(" \t", 7) != line->npos) {
                line->erase(0, line->find_first_not_of(" \t", 7));
                if (line->front() == '/' || line->front() == '!' || line->find('@') != line->npos) {
                    console::print(stderr, "\nSteering takes plain text only. Use /queue for @files.\n");
                } else if (line->size() + guidance_.size() + 1 > 4096) {
                    console::print(stderr, "\nGuidance limit reached (4096 bytes).\n");
                } else {
                    if (!guidance_.empty()) guidance_.push_back('\n');
                    guidance_ += *line;
                    console::print(stderr, "\nGuidance pending for this turn.\n");
                }
            } else if (line->starts_with("/queue ") && line->find_first_not_of(" \t", 7) != line->npos) {
                line->erase(0, line->find_first_not_of(" \t", 7));
                if (pending_.size() >= 8 || line->front() == '/' || line->front() == '!') {
                    console::print(stderr, "\nOnly eight follow-up prompts can be queued. No slash commands. No shell shortcuts.\n");
                } else {
                    pending_.push_back(std::move(*line));
                    console::print(stderr, "\nQueued follow-up " + std::to_string(pending_.size()) + ". /drop clears.\n");
                }
            } else if (!line->empty()) {
                console::print(stderr, "\nBusy. Use /steer TEXT, /queue TEXT, /drop, /pause, /go, /tasks or /cancel [ID].\n");
            }
        }
        return cancelled_;
    }

    std::string take_guidance() {
        if (poll(true) || console::TurnInterrupt::cancelled()) throw Cancelled{};
        return std::exchange(guidance_, {});
    }

    bool pending_guidance() const { return !guidance_.empty(); }

    std::string task_status() const {
        // Numeric IDs belong to this turn only. Omit task prompts and worker report text.
        // 数字编号仅属于当前轮次，不显示任务提示词和子代理报告原文。
        std::string out;
        if (tasks_) {
            for (const auto& task : tasks_->snapshot()) {
                out += "  #" + std::to_string(task.id) + "  " + task.owner + "  ";
                switch (task.state) {
                case TaskState::Running: out += tasks_->is_cancelled(task.id) ? "cancelling" : "running"; break;
                case TaskState::Completed: out += "completed"; break;
                case TaskState::Cancelled: out += "cancelled"; break;
                case TaskState::Failed: out += "failed"; break;
                }
                if (task.charged)
                    out += "  requests=" + std::to_string(task.requests) + "  calls=" + std::to_string(task.calls);
                out += '\n';
            }
        }
        if (out.empty()) return "\nNo subagent tasks in this turn.\n";
        return "\nSubagent tasks  /cancel ID stops one running worker\n" + out;
    }

    void before_action() {
        if (poll(true) || console::TurnInterrupt::cancelled()) throw Cancelled{};
        if (!paused_) return;
        console::print(stderr, "\nPaused. /go to resume, /cancel to stop.\n");
        while (paused_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (poll() || console::TurnInterrupt::cancelled()) throw Cancelled{};
        }
    }
private:
    void cancel_worker(std::string_view input) {
        const auto start = input.find_first_not_of(" \t");
        if (start != input.npos) input = input.substr(start, input.find_last_not_of(" \t") - start + 1);
        std::size_t id{};
        const auto [end, ec] = std::from_chars(input.data(), input.data() + input.size(), id);
        if (ec != std::errc{} || end != input.data() + input.size() || !id || input.starts_with('0')) {
            console::print(stderr, "\nUse /cancel ID with a numeric ID from /tasks.\n");
        } else if (!tasks_ || !tasks_->cancel_task(id)) {
            console::print(stderr, "\nNo running subagent #" + std::to_string(id) + " in this turn.\n");
        } else {
            console::print(stderr, "\nCancellation requested for subagent #" + std::to_string(id) + ".\n");
        }
    }

    using Clock = std::chrono::steady_clock;
    const std::thread::id owner_ = std::this_thread::get_id();
    Clock::time_point next_{};
    std::deque<std::string>& pending_;
    ChatScreen* screen_;
    TaskBoard* tasks_;
    std::string guidance_;
    bool paused_ = false;
    bool cancelled_ = false;
};

} // namespace mint（命名空间结束）
