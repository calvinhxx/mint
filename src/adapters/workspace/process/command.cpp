#include "workspace/workspace.h"
#include "core/text.h"
#include "core/tool.h"
#include "job_store.h"
#include "shell_process.h"

#include <chrono>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

bool visible_line(std::string_view text) {
    return is_text(text) && text.find_first_of("\t\r\n") == text.npos && !unsafe_display(text);
}

std::string sandbox_policy_line(ShellSandbox sandbox, const ShellSandboxInfo& info) {
    switch (sandbox) {
    case ShellSandbox::Off:
        return "Policy: unsandboxed (runs as you; can modify files outside this project and use the network)\n";
    case ShellSandbox::WorkspaceWrite:
        return "Policy: workspace-write (" + info.backend + "; writes limited to workspace, network blocked)\n";
    case ShellSandbox::ReadOnly:
        return "Policy: read-only (" + info.backend + "; writes and network blocked)\n";
    }
    return "Policy: unsandboxed\n";
}

void validate_sandbox(ShellSandbox sandbox, const ShellSandboxInfo& info) {
    if (sandbox != ShellSandbox::Off && !info.available)
        throw std::runtime_error("Requested shell sandbox policy is unavailable on this platform. "
                                 "Use --sandbox off to run unsandboxed.");
}

void validate_approval(const ApproveCommand& approve, const std::filesystem::path& root) {
    if (!approve) throw std::runtime_error("Commands require approval.");
    if (!visible_line(root.native())) throw std::runtime_error("Cannot display the working directory.");
}

} // namespace（匿名命名空间）

ShellSandboxInfo Workspace::sandbox_info() noexcept { return shell_sandbox_info(); }

void Workspace::validate_command(std::string_view command) {
    if (command.size() > 1024 || command.find_first_not_of(' ') == command.npos || !visible_line(command))
        throw std::runtime_error("Expected a single visible command of 1 to 1024 UTF-8 bytes.");
}

std::string Workspace::run_command(std::string command, std::int64_t timeout_seconds,
                                   const ApproveCommand& approve, const std::function<bool()>& cancelled,
                                   ShellSandbox sandbox) const {
    validate_approval(approve, root_path());
    if (timeout_seconds < 1 || timeout_seconds > 120) throw std::runtime_error("Invalid command timeout.");
    const auto info = sandbox_info();
    validate_command(command);
    validate_sandbox(sandbox, info);
    // Pin the reviewed directory before invoking user code.
    // 调用用户审批前固定待审的工作目录。
    const ShellDirectory directory(root_path());
    const auto seconds = std::to_string(timeout_seconds);
    const auto policy = sandbox_policy_line(sandbox, info);
    const auto preview = "Working directory: " + root_path().native() + "\nTimeout: " + seconds +
        " s\nShell: /bin/sh\n" + policy + "Output goes to the model.\n"
        "$ " + command + "\n";
    approve_command(approve, {command, preview, sandbox, false}, cancelled, "User declined this command. Do not retry it.");
    auto result = directory.run(command, std::chrono::seconds(timeout_seconds), cancelled, sandbox);
    std::string spill_id;
    if (result.truncated && !result.full_output.empty())
        spill_id = store_spill(std::move(result.full_output), result.full_output_truncated);
    std::string report;
    if (result.timed_out) report = "Command timed out after " + seconds + " s.";
    else if (result.signal) report = "Terminated by signal " + std::to_string(result.signal) + ".";
    else report = "Exit code: " + std::to_string(result.exit_code);
    // Keep the spill hint on the status header so truncated output still ends cleanly with its tail.
    // 将归档提示放在首行状态头中，保证截断输出的末尾内容保持不变。
    if (result.truncated) {
        if (!spill_id.empty())
            report += " (output truncated; spill_id=" + spill_id + "; use read_spill)";
        else
            report += " (output truncated)";
    }
    if (!result.output.empty()) report += "\n" + clean_output(result.output);
    if (result.timed_out || result.signal) throw std::runtime_error(report);
    if (result.exit_code) throw CommandFailed(result.exit_code, report);
    return report;
}

std::string Workspace::start_job(std::string command, const ApproveCommand& approve,
                                 const std::function<bool()>& cancelled, ShellSandbox sandbox) const {
    validate_approval(approve, root_path());
    const auto info = sandbox_info();
    validate_command(command);
    validate_sandbox(sandbox, info);
    jobs().check_capacity();
    const ShellDirectory directory(root_path());
    const auto preview = "Mode: background job (session-scoped; stopped automatically when Mint exits)\n"
                         "Working directory: " + root_path().native() + "\nShell: /bin/sh\n" +
                         sandbox_policy_line(sandbox, info) + "$ " + command + "\n";
    approve_command(approve, {command, preview, sandbox, true}, cancelled, "User declined this command.");
    return jobs().start(directory, std::move(command), sandbox);
}

std::vector<BackgroundJobInfo> Workspace::list_jobs() const { return jobs().list(); }
std::string Workspace::read_job(std::string_view id) const { return jobs().read(id); }
std::string Workspace::stop_job(std::string_view id) const { return jobs().stop(id); }
void Workspace::stop_all_jobs() const { jobs().stop_all(); }

HookResult Workspace::run_hook(std::string command, std::string_view, std::string_view payload_json,
                               std::int64_t timeout_seconds, const std::function<bool()>& cancelled,
                               ShellSandbox sandbox) const {
    if (timeout_seconds < 1 || timeout_seconds > 30) throw std::runtime_error("Invalid hook timeout.");
    validate_command(command);
    validate_sandbox(sandbox, sandbox_info());
    const ShellDirectory directory(root_path());
    const auto result = directory.run_hook(command, payload_json, std::chrono::seconds(timeout_seconds),
                                           cancelled, sandbox);
    return {result.exit_code, result.signal, result.timed_out, clean_output(result.output)};
}

} // namespace mint（命名空间结束）
