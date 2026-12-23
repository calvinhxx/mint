#pragma once

#include "cli/console.h"
#include "core/cancellation.h"

#include <chrono>
#include <deque>
#include <thread>
#include <utility>

namespace mint {

// Poll on the terminal owner only. No reader thread can compete with a permission dialog.
// 只由终端所属线程轮询，避免读取线程与审批对话框争用输入。
class TurnInput {
public:
    explicit TurnInput(std::deque<std::string>& pending) : pending_(pending) {}

    bool poll(bool force = false) {
        if (std::this_thread::get_id() != owner_) return false;
        const auto now = Clock::now();
        if (cancelled_ || (!force && now < next_)) return cancelled_;
        next_ = now + std::chrono::milliseconds(40);
        for (unsigned n = 0; n < 16; ++n) {
            auto line = console::pending_line();
            if (!line) break;
            if (*line == "/cancel") {
                cancelled_ = true;
                return true;
            }
            if (*line == "/pause") {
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
                console::print(stderr, "\nBusy. Use /steer TEXT, /queue TEXT, /drop, /pause, /go or /cancel.\n");
            }
        }
        return cancelled_;
    }

    std::string take_guidance() {
        if (poll(true) || console::TurnInterrupt::cancelled()) throw Cancelled{};
        return std::exchange(guidance_, {});
    }

    bool pending_guidance() const { return !guidance_.empty(); }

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
    using Clock = std::chrono::steady_clock;
    const std::thread::id owner_ = std::this_thread::get_id();
    Clock::time_point next_{};
    std::deque<std::string>& pending_;
    std::string guidance_;
    bool paused_ = false;
    bool cancelled_ = false;
};

} // namespace mint（命名空间结束）
