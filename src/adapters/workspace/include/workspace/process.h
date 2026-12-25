#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace mint {

enum class ShellSandbox { Off, WorkspaceWrite, ReadOnly };
enum class CommandOrigin { Model, Terminal };

struct CommandApproval {
    std::string_view command;
    std::string_view preview;
    ShellSandbox sandbox;
    bool background;
    CommandOrigin origin = CommandOrigin::Model;

    // Existing preview-only hosts can still accept a string_view.
    // 旧版仅使用预览文本的宿主仍能接收 string_view。
    operator std::string_view() const noexcept { return preview; }
};

using ApproveCommand = std::function<bool(const CommandApproval&)>;

struct ShellSandboxInfo {
    bool available = false;
    std::string backend;
};

struct GitReview {
    std::string baseline;
    std::string status;
    std::string diff;
    bool truncated = false;

    bool empty() const noexcept { return diff.empty() && status.empty(); }
};

struct HookResult {
    int exit_code = 0;
    int signal = 0;
    bool timed_out = false;
    std::string output;

    bool ok() const noexcept { return !timed_out && signal == 0 && exit_code == 0; }
};

struct BackgroundJobInfo {
    std::string id;
    std::string command;
    bool running = false;
    int exit_code = 0;
    int signal = 0;
    bool truncated = false;
    std::size_t output_bytes = 0;
};

} // namespace mint（命名空间结束）
