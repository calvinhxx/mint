#include "core/cancellation.h"
#include "process/shell_process.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/temp_dir.h"
#include "workspace/workspace.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
using mint::test::check;
using mint::test::expect_error;
using mint::ShellSandbox;

constexpr auto yes = [](const mint::CommandApproval&) { return true; };

bool wait_until(auto ready, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(25ms);
    }
    return true;
}

void approvals(const fs::path& root) {
    const mint::Workspace workspace(root);
    const std::string command = "[IO.File]::WriteAllText('marker', 'ran')";
    const auto deny = [&](const mint::CommandApproval& request) {
        check(request.command == command && request.sandbox == ShellSandbox::Off);
        for (const auto part : {"项目 空格", "PowerShell", "unsandboxed", command.c_str()})
            check(request.preview.find(part) != request.preview.npos, "Incomplete approval preview");
        return false;
    };
    check(expect_error([&] { workspace.run_command(command, 5, deny); }).find("declined") != std::string::npos);
    check(expect_error([&] { workspace.start_job(command, deny); }).find("declined") != std::string::npos);
    check(workspace.list_jobs().empty() && !fs::exists(root / "marker"));

    const auto never = [](const auto&) { check(false, "Unsupported sandbox reached approval"); return true; };
    check(!workspace.sandbox_info().available);
    for (const auto policy : {ShellSandbox::ReadOnly, ShellSandbox::WorkspaceWrite}) {
        expect_error([&] { workspace.run_command(command, 5, never, {}, policy); });
        expect_error([&] { workspace.start_job(command, never, {}, policy); });
        expect_error([&] { workspace.run_hook(command, "pre_turn", "{}", 5, {}, policy); });
    }
    check(!fs::exists(root / "marker"));

    // The approved directory must stay pinned or a replacement must fail revalidation.
    // 审批目录必须被固定，或在目录被替换后拒绝执行。
    const auto moved = root.parent_path() / "moved";
    bool asked = false;
    expect_error([&] {
        workspace.run_command(command, 5, [&](const auto&) {
            asked = true;
            std::error_code ec;
            fs::rename(root, moved, ec);
            if (ec) return false;
            check(fs::create_directory(root));
            return true;
        });
    });
    check(asked && !fs::exists(root / "marker") && !fs::exists(moved / "marker"));
}

void foreground(const fs::path& root) {
    const mint::test::EnvVar key("OPENAI_API_KEY", "dummy");
    const mint::test::EnvVar token("EXAMPLE_BUILD_TOKEN", "dummy");
    const auto cwd = fs::current_path();
    const auto result = mint::ShellDirectory(root).run(
        "if ($env:OPENAI_API_KEY -or $env:EXAMPLE_BUILD_TOKEN) { exit 8 }; "
        "if ([Console]::In.Read() -ne -1) { exit 9 }; "
        "[Console]::Write((Get-Location).Path); [Console]::Error.Write('/输出'); exit 17", 10s);
    check(result.exit_code == 17 && !result.signal && !result.timed_out, "Wrong status, environment or stdin");
    check(result.output.ends_with("项目 空格/输出") && fs::current_path() == cwd, "Wrong cwd or merged streams");

    const mint::Workspace workspace(root);
    const auto local = workspace.run_command("[Console]::Write('private'*2000)", 10, yes, {},
                                             ShellSandbox::Off, mint::CommandOrigin::Terminal);
    check(local.find("spill_id") == local.npos);
    expect_error([&] { workspace.read_spill("spill-1"); });
    const auto report = workspace.run_command("[Console]::Write('A'*6000 + 'middle' + 'B'*6000)", 10, yes);
    check(report.find("spill_id=spill-1") != report.npos && report.find("middle") == report.npos);
    check(report.ends_with(std::string(4096, 'B')));
    check(workspace.read_spill("spill-1", 4096).find("middle") != std::string::npos);
}

void hook(const fs::path& root) {
    // Fill stdout before consuming stdin. A sequential writer and reader would deadlock.
    // 先写满输出管道再消费输入，顺序读写会产生死锁。
    const auto result = mint::ShellDirectory(root).run_hook(
        "[Console]::Write('y'*163840); $s = [Console]::In.ReadToEnd(); "
        "if ($s -cne ('x'*163840 + '尾')) { exit 7 }",
        std::string(160 * 1024, 'x') + "尾", 10s);
    check(!result.timed_out && !result.exit_code && result.truncated && result.output == std::string(4096, 'y'),
          "Hook lost UTF-8 stdin or blocked on its output pipe");
}

void interruption(const fs::path& root) {
    const mint::ShellDirectory directory(root);
    const auto result = directory.run("Start-Sleep -Seconds 30", 500ms);
    check(result.timed_out, "Missing timeout");

    // Only the grandchild owns this exclusive file. Its release proves cancellation reached the process tree.
    // 仅孙进程独占此文件，用文件解锁验证取消操作已传递到进程树。
    const auto marker = root / "child-lock";
    const auto locked = [&] { return fs::exists(marker) && !std::ifstream(marker); };
    try {
        directory.run(R"(& "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" )"
                      "-NoProfile -NonInteractive -Command '$f = [IO.File]::Create(''child-lock''); "
                      "Start-Sleep -Seconds 30'", 10s, locked);
        check(false, "Missing cancellation");
    } catch (const mint::Cancelled&) {}
    check(wait_until([&] { return std::ifstream(marker).good(); }, 2s), "Grandchild outlived cancellation");
}

void background(const fs::path& root) {
    const mint::Workspace workspace(root);
    const auto id = workspace.start_job("[Console]::Write('z'*300000 + 'tail'); Start-Sleep -Seconds 30", yes);
    const auto complete = [&] {
        const auto jobs = workspace.list_jobs();
        check(jobs.size() == 1 && jobs.front().running, "Job exited early");
        return jobs.front().truncated && jobs.front().output_bytes == 256 * 1024 &&
               workspace.read_job(id).ends_with("tail\n");
    };
    check(wait_until(complete, 10s), "Job stalled on output or lost its tail");
    check(workspace.stop_job(id).starts_with("Stopped") && !workspace.list_jobs().front().running);
    check(workspace.read_job(id).ends_with("tail\n"), "Stopping a job lost its output");

    // A normally completed job retains both queued output and the native executable's exit code.
    // 正常结束的任务要保留已排队的输出和原生可执行程序的退出码。
    const auto completed = workspace.start_job(
        R"([Console]::Write('native'); & "$env:SystemRoot\System32\cmd.exe" /d /c "exit 23")", yes);
    check(wait_until([&] { return !workspace.list_jobs().back().running; }, 10s), "Job did not finish");
    check(workspace.list_jobs().back().exit_code == 23 && workspace.read_job(completed).ends_with("native\n"),
          "Missing native command status or output");
}
void exit_codes_and_streams(const fs::path& root) {
    const mint::ShellDirectory directory(root);
    // Single-line and multi-line stderr redirected with 2>&1 must preserve exit code 0.
    // 2>&1 重定向的单行及多行标准错误输出在退出码为 0 时必须保留 0。
    const auto single_err = directory.run(
        R"(& "$env:SystemRoot\System32\cmd.exe" /d /c "echo one 1>&2 & exit 0" 2>&1)", 10s);
    check(!single_err.timed_out && single_err.exit_code == 0, "Single-line 2>&1 stderr misreported exit code");
    const auto multi_err = directory.run(
        R"(& "$env:SystemRoot\System32\cmd.exe" /d /c "echo one 1>&2 & echo two 1>&2 & exit 0" 2>&1)", 10s);
    check(!multi_err.timed_out && multi_err.exit_code == 0, "Multi-line 2>&1 stderr misreported exit code");

    // Nonzero native exit code must be preserved even when stderr is redirected via 2>&1.
    // 即使通过 2>&1 重定向标准错误输出，非零原生退出码也必须原样保留。
    const auto native_fail = directory.run(
        R"(& "$env:SystemRoot\System32\cmd.exe" /d /c "echo bad 1>&2 & exit 19" 2>&1)", 10s);
    check(!native_fail.timed_out && native_fail.exit_code == 19, "Native exit code was not preserved");

    // Cmdlet failure without changing $LASTEXITCODE must still report exit code 1.
    // 未修改 $LASTEXITCODE 的 cmdlet 失败仍须返回退出码 1。
    const auto cmdlet_fail = directory.run("Get-Item 'definitely-missing-mint-test-file'", 10s);
    check(!cmdlet_fail.timed_out && cmdlet_fail.exit_code == 1, "Cmdlet failure did not return exit 1");

    // cwd runs inside a workspace subdirectory and rejects escapes outside root.
    // cwd 应在工作区子目录中运行，并拒绝逃逸出工作区的路径。
    const auto sub = root / "sub" / "nested";
    check(fs::create_directories(sub));
    const auto in_sub = directory.run("[Console]::Write((Get-Location).Path)", 10s, {}, ShellSandbox::Off, "sub/nested");
    check(in_sub.exit_code == 0 && in_sub.output.ends_with("sub\\nested"), "cwd did not enter subdirectory");
    const auto expect_invalid = [](auto&& operation) {
        bool threw = false;
        try {
            operation();
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        check(threw, "Expected invalid_argument for escaping cwd");
    };
    expect_invalid([&] { directory.run("Write-Output 'no'", 10s, {}, ShellSandbox::Off, "../escape"); });
    expect_invalid([&] { directory.run("Write-Output 'no'", 10s, {}, ShellSandbox::Off, "sub/../../escape"); });
    expect_invalid([&] { directory.run("Write-Output 'no'", 10s, {}, ShellSandbox::Off, root.parent_path()); });

    // on_output streams captured output chunks.
    // on_output 回调应流式接收捕获的输出分片。
    std::string streamed;
    const auto stream_res = directory.run(
        "[Console]::Write('chunk-a'); Start-Sleep -Milliseconds 30; [Console]::Write('chunk-b')",
        10s, {}, ShellSandbox::Off, {}, [&](std::string_view chunk) { streamed.append(chunk); });
    check(stream_res.exit_code == 0 && streamed == "chunk-achunk-b" && stream_res.output == "chunk-achunk-b",
          "on_output did not receive expected streamed output");
}
} // namespace（匿名命名空间）

int main() try {
    const mint::test::TempDir temp("process");
    const auto root = temp.path / u8"项目 空格";
    check(fs::create_directory(root));
    approvals(root);
    foreground(root);
    hook(root);
    interruption(root);
    background(root);
    exit_codes_and_streams(root);
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
