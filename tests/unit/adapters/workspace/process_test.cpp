#include "core/cancellation.h"
#include "process/shell_process.h"
#include "workspace/workspace.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/temp_dir.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

mint::ProcessResult run_process(const fs::path& root, const std::string& command,
                                std::chrono::milliseconds timeout, const std::function<bool()>& cancelled = {}) {
    return mint::ShellDirectory(root).run(command, timeout, cancelled);
}

using mint::test::check;

void isolation(const fs::path& root) {
    const mint::test::EnvVar key("OPENAI_API_KEY", "dummy");
    const mint::test::EnvVar token("EXAMPLE_BUILD_TOKEN", "dummy");
    const auto env = run_process(root, R"(printf 'ok%s' "${OPENAI_API_KEY+key}${EXAMPLE_BUILD_TOKEN+token}")", 5s);
    check(env.exit_code == 0 && env.output == "ok", "Child inherited credentials");

    // Make stdin readable and leave an unrelated, inheritable descriptor open.
    // 给标准输入准备可读内容，同时打开一个可继承的无关文件描述符。
    std::ofstream(root / "private") << "private\n";
    const int saved = ::dup(STDIN_FILENO);
    const int file = ::open((root / "private").c_str(), O_RDONLY);
    check(file >= 0 && ::dup2(file, STDIN_FILENO) == 0, "Cannot prepare stdin");
    const int extra = ::fcntl(file, F_DUPFD, 20);
    check(extra >= 0, "Cannot prepare extra descriptor");
    const auto child = run_process(root, "/bin/cat; /bin/cat /dev/fd/" +
                                   std::to_string(extra) + " 2>/dev/null || :; printf done", 5s);
    ::close(extra);
    ::close(file);
    if (saved >= 0) {
        ::dup2(saved, STDIN_FILENO);
        ::close(saved);
    }
    check(child.exit_code == 0 && child.output == "done", "Child inherited stdin or an open file");
}

void closed_standard_streams(const fs::path& root) {
    // A host may start without stdin. The pinned directory and pipe ends must not alias child streams.
    // 宿主可能未打开标准输入。固定的目录和管道描述符不能与子进程标准流互相覆盖。
    const int saved = ::dup(STDIN_FILENO);
    ::close(STDIN_FILENO);
    const auto run = run_process(root, "pwd -P; printf ok >&2", 5s);
    if (saved >= 0) {
        check(::dup2(saved, STDIN_FILENO) >= 0, "Cannot restore stdin");
        ::close(saved);
    }
    check(run.exit_code == 0 && run.output == root.string() + "\nok", "Closed stdin affected process setup");
}

void output_limits(const fs::path& root) {
    const std::string head(4096, '\0'), tail(4096, 'z');
    for (const auto middle : {0u, 1u, 256u * 1024}) {
        std::ofstream(root / "data", std::ios::binary) << head << std::string(middle, 'x') << tail;
        const auto result = run_process(root, "/bin/cat data", 5s);
        check(result.exit_code == 0 && result.truncated == (middle > 0), "Wrong output limit");
        check(result.output == head + (middle ? "\n[output truncated]\n" : "") + tail,
               "Wrong head or tail of binary output");
    }
}

void queued_output(const fs::path& root) {
    // Observe exit without reaping before the first poll so only the final drain can read the output.
    // 在首次轮询前等待子进程退出但不回收，让输出只能在最后排空管道时被读取。
    bool exited = false;
    const auto result = run_process(root, "printf queued; printf tail >&2", 5s, [&] {
        if (exited) return false;
        siginfo_t status{};
        while (::waitid(P_ALL, 0, &status, WEXITED | WNOWAIT) < 0) {
            if (errno == ECHILD) return false;
            if (errno != EINTR) throw std::runtime_error("Cannot observe command exit");
        }
        exited = true;
        return false;
    });
    check(exited && result.exit_code == 0 && result.output == "queuedtail", "Lost queued output after exit");
}

void interruption(const fs::path& root) {
    // A surviving grandchild would leave a marker even after the shell has been reaped.
    // 即使外层 Shell 已被回收，存活的孙进程仍会在稍后创建标记文件。
    try {
        run_process(root, "(: > ready; /bin/sleep 1; : > after-cancel) & wait", 5s,
                    [&] { return fs::exists(root / "ready"); });
        throw std::logic_error("Cancellation did not propagate");
    } catch (const mint::Cancelled&) {
        check(fs::exists(root / "ready"), "Command cancelled before starting");
    }
    const auto result = run_process(root, "(printf ready; /bin/sleep 1; : > after-timeout) & wait", 500ms);
    check(result.timed_out && result.output == "ready", "Timeout lost partial output");
    check(::waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD, "Unreaped shell");
    std::this_thread::sleep_for(1100ms);
    check(!fs::exists(root / "after-cancel") && !fs::exists(root / "after-timeout"),
           "Process group outlived cancellation or timeout");
}

void edited_script(const fs::path& root) {
    const auto path = root / "check-script";
    std::ofstream(path) << "#!/bin/sh\nprintf before\n";
    fs::permissions(path, fs::perms::owner_all);
    if (::access(path.c_str(), X_OK) != 0) return;
    mint::Workspace workspace(root);
    const auto history = workspace.enable_checkpoints();
    const auto yes = [](std::string_view) { return true; };
    history->begin_turn();
    workspace.apply({"check-script", "before", "after"}, yes);
    check(workspace.run_command("./check-script", 5, yes).ends_with("after"), "Edited script cannot run");
    check(history->finish_turn().find("Shell approvals") != std::string::npos, "Missing shell notice");
    history->undo(0, yes);
    check(run_process(root, "./check-script", 5s).output == "before", "Restored script cannot run");
}

void directory_swap(const fs::path& root) {
    fs::create_directory(root / "project");
    const mint::ShellDirectory approved(root / "project");
    fs::rename(root / "project", root / "moved");
    fs::create_directory(root / "project");
    try {
        approved.run("echo ran > marker", 5s);
        throw std::logic_error("Replaced directory accepted");
    } catch (const std::runtime_error&) {}
    check(!fs::exists(root / "project/marker") && !fs::exists(root / "moved/marker"), "Stale approval");
}

void sandbox_policies(const fs::path& root) {
    const auto ws_dir = root / "sandbox-ws";
    fs::create_directory(ws_dir);
    const auto outside = root / "sandbox-outside";
    std::error_code ignored;
    fs::remove(outside, ignored);
    const auto info = mint::Workspace::sandbox_info();
    if (!info.available) {
        try {
            mint::ShellDirectory(ws_dir).run("echo ok", 5s, {}, mint::ShellSandbox::ReadOnly);
            throw std::logic_error("Unavailable sandbox should fail closed");
        } catch (const std::runtime_error&) {}
        return;
    }
    const auto ro = mint::ShellDirectory(ws_dir).run(
        "touch inside-ro 2>/dev/null || printf blocked", 5s, {}, mint::ShellSandbox::ReadOnly);
    check(ro.exit_code == 0 && ro.output == "blocked" && !fs::exists(ws_dir / "inside-ro"),
           "Read-only sandbox allowed workspace write");

    fs::create_directory(ws_dir / ".git");
    fs::create_directory(ws_dir / ".mint");
    fs::create_directory(ws_dir / ".agents");
    fs::create_directory(ws_dir / ".claude");
    std::ofstream(ws_dir / "AGENTS.md") << "rules\n";
    const auto ww = mint::ShellDirectory(ws_dir).run(
        "touch inside-ww && touch \"$TMPDIR/sb-tmp\" && "
        "(touch .git/hook 2>/dev/null && printf git-leaked || printf git-blocked) && "
        "(touch .mint/cfg 2>/dev/null && printf mint-leaked || printf mint-blocked) && "
        "(touch .agents/a 2>/dev/null && printf agents-leaked || printf agents-blocked) && "
        "(touch .claude/c 2>/dev/null && printf claude-leaked || printf claude-blocked) && "
        "(/bin/sh -c 'echo bad >> AGENTS.md' 2>/dev/null && printf md-leaked || printf md-blocked) && "
        "(touch '" + outside.string() + "' 2>/dev/null && printf leaked || printf blocked)",
        5s, {}, mint::ShellSandbox::WorkspaceWrite);
    check(ww.exit_code == 0 &&
          ww.output == "git-blockedmint-blockedagents-blockedclaude-blockedmd-blockedblocked" &&
          fs::exists(ws_dir / "inside-ww") && !fs::exists(ws_dir / ".git/hook") &&
          !fs::exists(ws_dir / ".mint/cfg") && !fs::exists(ws_dir / ".agents/a") &&
          !fs::exists(ws_dir / ".claude/c") && !fs::exists(outside),
          "Workspace-write sandbox failed temp write, protected path guard, or write isolation");

    // Verify run_hook handles large bidirectional payloads without pipe deadlock.
    // 验证 run_hook 处理双向大数据量时不会发生管道死锁。
    const std::string big_stdin(160 * 1024, 'x');
    const auto hook_res = mint::ShellDirectory(ws_dir).run_hook(
        "head -c 163840 /dev/zero | tr '\\0' 'y'; cat >/dev/null; printf done",
        big_stdin, 5s);
    check(!hook_res.timed_out && hook_res.exit_code == 0 && hook_res.truncated,
          "run_hook deadlocked or failed on large bidirectional pipe payload");

    // Verify background jobs drain high-volume output without blocking on OS pipe buffers.
    // 验证后台任务持续排空大量输出，不会因系统管道写满而阻塞。
    mint::Workspace bg_ws(ws_dir);
    const auto yes = [](std::string_view) { return true; };
    const auto job_id = bg_ws.start_job("head -c 163840 /dev/zero | tr '\\0' 'z'", yes);
    bool finished = false;
    for (int i = 0; i < 80; ++i) {
        const auto jobs = bg_ws.list_jobs();
        if (!jobs.empty() && !jobs.front().running) {
            finished = true;
            check(jobs.front().exit_code == 0 && jobs.front().output_bytes >= 163840,
                  "Background job exited unexpectedly or dropped output");
            break;
        }
        std::this_thread::sleep_for(50ms);
    }
    check(finished, "Background job stalled on pipe buffer");
    static_cast<void>(bg_ws.read_job(job_id));
}

void git_review_readonly(const fs::path& root) {
    const auto repo = root / "git-repo";
    fs::create_directory(repo);
    const mint::Workspace non_git(repo);
    try {
        static_cast<void>(non_git.git_review());
        throw std::logic_error("Expected non-git directory to fail");
    } catch (const std::runtime_error&) {}

    const auto init = run_process(
        repo,
        "git init -q && git config user.email t@example.com && git config user.name Tester && "
        "printf 'alpha\\n' > a.txt && git add a.txt && git commit -qm init",
        10s);
    if (init.exit_code != 0) return;

    const mint::Workspace ws(repo);
    check(ws.git_review().empty(), "Clean repo should report no changes");
    std::ofstream(repo / "a.txt") << "alpha\nbeta\n";
    const auto review = ws.git_review();
    check(!review.empty() && review.baseline == "working tree vs HEAD", "Wrong baseline");
    check(review.diff.find("+beta") != std::string::npos, "Missing diff line");
    const auto by_ref = ws.git_review("HEAD");
    check(by_ref.baseline == "working tree vs HEAD" && by_ref.diff.find("+beta") != std::string::npos,
           "Wrong diff for explicit HEAD");
    try {
        static_cast<void>(ws.git_review("-bad"));
        throw std::logic_error("Expected invalid git ref to be rejected");
    } catch (const std::runtime_error&) {}
}

void spill_storage(const fs::path& root) {
    const auto dir = root / "spill-ws";
    fs::create_directory(dir);
    mint::Workspace ws(dir);
    const auto yes = [](std::string_view) { return true; };

    const std::string marker = "MIDDLE_SPILL_MARKER_12345";
    std::ofstream(dir / "big.txt") << std::string(6000, 'A') << marker << std::string(6000, 'B');
    const auto report = ws.run_command("/bin/cat big.txt", 5, yes);
    check(report.find("spill_id=spill-1") != std::string::npos, "Missing spill ID in truncated header");
    check(report.find("[output truncated]") != std::string::npos, "Missing truncation marker");
    check(report.find(marker) == std::string::npos, "Middle marker should not appear in truncated summary");

    const auto page1 = ws.read_spill("spill-1", 0, 4096);
    const auto page2 = ws.read_spill("spill-1", 4096, 4096);
    check(page1.find("next_offset: 4096") != std::string::npos, "Missing next_offset on spill page 1");
    check(page2.find(marker) != std::string::npos, "Spill page 2 missing middle marker");
    const auto page3 = ws.read_spill("spill-1", 8192, 8192);
    check(page3.find("[end of spill]") != std::string::npos, "Missing end of spill footer");

    ws.clear_spills();
    bool cleared = false;
    try {
        static_cast<void>(ws.read_spill("spill-1", 0, 100));
    } catch (const std::runtime_error&) {
        cleared = true;
    }
    check(cleared, "Cleared spill should no longer be readable");

    // Verify eviction when exceeding 16 spills.
    // 验证超过 16 个归档时淘汰最早的条目。
    std::string last_id;
    for (int i = 0; i < 17; ++i) {
        const auto out = ws.run_command("/bin/cat big.txt", 5, yes);
        const auto pos = out.find("spill_id=");
        check(pos != std::string::npos, "Missing spill ID during eviction test");
        const auto end = out.find(';', pos);
        last_id = out.substr(pos + 9, end - (pos + 9));
    }
    bool evicted = false;
    try {
        static_cast<void>(ws.read_spill("spill-2", 0, 64));
    } catch (const std::runtime_error&) {
        evicted = true;
    }
    check(evicted, "Oldest spill was not evicted after 17 entries");
    check(ws.read_spill(last_id, 0, 64).find(last_id) != std::string::npos, "Newest spill unreadable");
}

void job_slot_during_approval(const fs::path& root) {
    const auto path = root / "capacity";
    fs::create_directory(path);
    mint::Workspace ws(path);
    const auto yes = [](std::string_view) { return true; };
    for (int i = 0; i < 3; ++i) ws.start_job("/bin/sleep 10", yes);
    bool full = false;
    try {
        ws.start_job("printf unexpected", [&](std::string_view) {
            ws.start_job("/bin/sleep 10", yes);
            // If launch is attempted before the capacity check, directory verification will fail first.
            // 若在检查名额前就尝试启动进程，工作目录校验将先报错。
            fs::rename(path, root / "capacity-moved");
            return true;
        });
    } catch (const std::runtime_error& error) {
        full = std::string_view(error.what()).starts_with("Maximum of 4");
    }
    check(full && ws.list_jobs().size() == 4, "Job capacity must be rechecked before launch");
    ws.stop_all_jobs();
}

void background_jobs(const fs::path& root) {
    const auto dir = root / "jobs-ws";
    fs::create_directory(dir);
    const auto yes = [](std::string_view) { return true; };
    const auto no = [](std::string_view) { return false; };

    mint::Workspace ws(dir);
    bool declined = false;
    try {
        static_cast<void>(ws.start_job("printf nope", no));
    } catch (const std::runtime_error&) {
        declined = true;
    }
    check(declined && ws.list_jobs().empty(), "Declined background job should not start");

    const auto id = ws.start_job("printf job-ok; /bin/sleep 10", yes);
    check(id == "job-1", "Unexpected first job ID");
    std::string output;
    for (int i = 0; i < 40; ++i) {
        output = ws.read_job(id);
        if (output.find("job-ok") != std::string::npos) break;
        std::this_thread::sleep_for(25ms);
    }
    check(output.find("[running]") != std::string::npos && output.find("job-ok") != std::string::npos,
           "Background job output not captured");
    check(ws.stop_job(id).find("Stopped") != std::string::npos, "Failed to stop running job");
    check(ws.read_job(id).find("[running]") == std::string::npos, "Stopped job still reported running");

    // Enforce max 4 concurrent running jobs.
    // 验证最多同时运行 4 个后台任务。
    for (int i = 0; i < 4; ++i)
        static_cast<void>(ws.start_job("/bin/sleep 10", yes));
    bool limited = false;
    try {
        static_cast<void>(ws.start_job("/bin/sleep 10", yes));
    } catch (const std::runtime_error&) {
        limited = true;
    }
    check(limited, "Exceeded max 4 concurrent background jobs");
    ws.stop_all_jobs();

    // Destroying Workspace must stop active job process groups.
    // 销毁工作区必须终止仍在运行的后台进程组。
    const auto marker = dir / "survived";
    {
        mint::Workspace scoped(dir);
        static_cast<void>(scoped.start_job("(: > ready-bg; /bin/sleep 0.5; : > survived) & wait", yes));
        for (int i = 0; i < 40 && !fs::exists(dir / "ready-bg"); ++i)
            std::this_thread::sleep_for(25ms);
        check(fs::exists(dir / "ready-bg"), "Scoped background job did not start");
    }
    std::this_thread::sleep_for(650ms);
    check(!fs::exists(marker), "Background job outlived Workspace destruction");
}

} // namespace（匿名命名空间）

int main() {
    const mint::test::TempDir fixture("process");
    const auto root = fs::canonical(fixture.path);
    const auto cwd = fs::current_path();
    const auto result = run_process(root, "pwd -P; printf out; printf err >&2; exit 17", 5s);
    check(result.output == root.string() + "\nouterr" && fs::current_path() == cwd,
           "Wrong working directory or combined output");
    check(result.exit_code == 17 && !result.signal && !result.timed_out, "Wrong exit status");
    check(run_process(root, "kill -TERM $$", 5s).signal == SIGTERM, "Missing termination signal");
    isolation(root);
    edited_script(root);
    directory_swap(root);
    sandbox_policies(root);
    git_review_readonly(root);
    spill_storage(root);
    job_slot_during_approval(root);
    background_jobs(root);
    closed_standard_streams(root);
    output_limits(root);
    queued_output(root);
    interruption(root);
}
