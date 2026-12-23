"""Check explicit plan approval, interrupted edits and fixed test discovery with a real terminal.
通过真实终端验证显式计划审批、中断的编辑与固定测试发现。
"""

import json
import os
import signal
import subprocess
import time

from support.approvals import EDIT, NEW, OLD, approval_process, preview
from support.cli import responses_env
from support.loopback import run_scripted
from support.responses import answer, call, completed
from support.terminal import read_until, send_line, terminal, terminal_process


def test_execution(mint, root, server):
    env = responses_env(root, server, PATH=os.defpath)
    note = root / "note.txt"
    note.write_text(OLD + "\n")
    server.calls, server.replies = [], []
    flags = [mint, "--edit", "--shell", "--verify", "test -f note.txt", "--session", "mode"]
    with terminal() as (master, slave), terminal_process(flags, root, env, slave) as process:
        def local(line):
            send_line(master, line)
            return read_until(master)

        read_until(master)
        local("/stream off")
        assert "No proposal" in local("/plan approve")
        local("/plan on")
        assert "read-only" in local("/jobs run touch unexpected")
        assert "read-only" in local("/undo")
        assert "No project checks" in local("/checks")
        assert not server.calls
        shell = call("bad", "run_command", command="touch unexpected")
        server.replies = [completed(EDIT, shell), answer("Propose changing note.txt")]
        proposed = local("fix the note")
        assert "Plan ready" in proposed and "Apply this" not in proposed and "Run this" not in proposed
        assert not (root / "unexpected").exists() and note.read_text() == OLD + "\n"
        assert "Propose changing" in local("/plan")
        server.replies = [completed(EDIT), answer("fixed")]
        send_line(master, "/plan approve")
        assert "note.txt" in preview(master)
        assert "Propose changing" in str(server.calls[-1][2]["input"])
        send_line(master, "y")
        assert "test -f note.txt" in read_until(master, "Run this command? [run/N] ")
        send_line(master, "run")
        assert "fixed" in read_until(master)
        assert note.read_text() == NEW + "\n" and "No proposal" in local("/plan approve")
        local("/plan on")
        assert "No task started" in local("/plan off")
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # Even a different call ID and an omitted default cannot replay a command after restart.
    # 重启后即使调用编号改变、默认参数被省略，也不能重放同一条命令。
    marker = root / "writes"
    once = call("do", "run_command", command="printf x >> writes", timeout_seconds=None)
    server.calls, server.replies = [], [completed(once), (503, {})]
    with approval_process([mint, "--shell", "--session", "interrupted", "write once"], root, env) as (master, proc):
        assert "printf x" in read_until(master, "Run this command? [run/N] ")
        send_line(master, "run")
        proc.communicate(timeout=5)
        assert proc.returncode == 1
    assert marker.read_text() == "x"
    index = next(p for p in (root / ".mint" / "sessions").rglob("*.json")
                 if json.loads(p.read_text())["name"] == "interrupted")
    assert "printf x" not in index.read_text() and len(json.loads(index.read_text())["paused_task"]["actions"]) == 1
    marker.write_text("user-change")
    server.calls, server.replies = [], [completed(call("again", "run_command", command="printf x >> writes")),
                                        answer("continued")]
    args = [mint, "--shell", "--resume", "interrupted", "--continue"]
    with approval_process(args, root, env) as (_, proc):
        stdout, _ = proc.communicate(timeout=5)
        assert proc.returncode == 0 and b"continued" in stdout
    assert marker.read_text() == "user-change" and "already attempted" in str(server.calls[-1][2]["input"])

    # A paused approval must still refer to the reviewed goal after an unrelated exchange.
    # 批准执行后若发生中断，即使中间有无关问答，续跑仍须使用当时审阅的目标。
    server.calls, server.replies = [], [answer("Proposal for the parser")]
    with terminal() as (master, slave), terminal_process([mint, "--plan", "--session", "anchor"], root, env, slave) as proc:
        read_until(master)
        send_line(master, "/stream off")
        read_until(master)
        send_line(master, "Investigate the parser")
        assert "Plan ready" in read_until(master)
        server.replies = [completed(call("read", "read_file", path="note.txt")), (429, {})]
        send_line(master, "/plan approve")
        assert "Task paused" in read_until(master)
        server.replies = [answer("Unrelated answer")]
        send_line(master, "Question about the compiler")
        assert "Unrelated answer" in read_until(master)
        send_line(master, "/exit")
        assert proc.wait(timeout=5) == 0
    server.calls, server.replies = [], [answer("continued")]
    with approval_process([mint, "--resume", "anchor", "--continue"], root, env) as (_, proc):
        stdout, _ = proc.communicate(timeout=5)
        assert proc.returncode == 0 and b"continued" in stdout
    resumed = str(server.calls[0][2]["input"])
    assert "Proposal for the parser" in resumed and "Investigate the parser" in resumed, resumed
    assert "Unrelated answer" not in resumed and "Question about the compiler" not in resumed

    # A process can change a file before a cancellation prevents delivery of the tool result.
    # 取消可能阻止工具结果返回，此前进程仍可能已经修改了文件。
    wait = call("wait", "run_command", command="printf y >> writes; sleep 20")
    server.calls, server.replies = [], [completed(wait)]
    with approval_process([mint, "--shell", "--session", "cancelled", "run"], root, env) as (master, proc):
        read_until(master, "Run this command? [run/N] ")
        send_line(master, "run")
        limit = time.monotonic() + 5
        while marker.read_text() != "user-changey":
            assert time.monotonic() < limit and proc.poll() is None
            time.sleep(0.02)
        proc.send_signal(signal.SIGINT)
        proc.communicate(timeout=5)
        assert proc.returncode != 0
    server.calls, server.replies = [], [completed(dict(wait, call_id="repeat")), answer("safe")]
    with approval_process([mint, "--shell", "--resume", "cancelled", "--continue"], root, env) as (_, proc):
        stdout, _ = proc.communicate(timeout=5)
        assert stdout == b"safe\n" and marker.read_text() == "user-changey", stdout
        assert "already attempted" in str(server.calls[-1][2]["input"])

    # A check selected by the user cannot disappear or change across a restart.
    # 用户选择的验收命令在重启后不能静默消失或更换。
    server.calls, server.replies = [], [completed(call("read", "read_file", path="note.txt")), (503, {})]
    with approval_process([mint, "--shell", "--verify", "true", "--session", "guard", "test"], root, env) as (_, proc):
        proc.communicate(timeout=5)
        assert proc.returncode == 1
    server.calls = []
    with approval_process([mint, "--resume", "guard", "--continue"], root, env) as (_, proc):
        proc.communicate(timeout=5)
        assert proc.returncode and not server.calls
    with terminal() as (master, slave), terminal_process([mint, "--resume", "guard"], root, env, slave) as proc:
        assert "Interrupted task" in read_until(master)
        send_line(master, "/continue show")
        assert "succeeded=1" in read_until(master)
        send_line(master, "/continue clear")
        assert "Interrupted task cleared" in read_until(master)
        send_line(master, "/continue")
        assert "No interrupted task" in read_until(master)
        send_line(master, "/exit")
        assert proc.wait(timeout=5) == 0 and not server.calls

    # Preview and decline the selected project command without depending on a local pytest installation.
    # 预览并拒绝选中的项目检查命令，不依赖本机安装 pytest。
    (root / "pytest.ini").touch()
    server.calls, server.replies = [], [answer("candidate")]
    args = [mint, "--shell", "--verify", "auto", "check"]
    with approval_process(args, root, env) as (master, proc):
        assert "python3 -m pytest -q" in read_until(master, "Run this command? [run/N] ")
        send_line(master, "no")
        stdout, _ = proc.communicate(timeout=5)
        assert proc.returncode == 1 and not stdout
    (root / "Cargo.toml").touch()
    server.calls = []
    with approval_process(args, root, env) as (master, proc):
        menu = read_until(master, "Verification> ")
        assert "cargo test" in menu and "python3 -m pytest -q" in menu and not server.calls
        send_line(master, "")
        proc.communicate(timeout=5)
        assert proc.returncode != 0 and not server.calls
    result = subprocess.run(args, cwd=root, env=env, capture_output=True, input=b"1\n", timeout=5)
    assert result.returncode != 0 and not server.calls

    # Noninteractive selection must never interpret a piped prompt as a check number.
    # 非交互模式不能将管道传入的问题解释为检查命令的编号。
    for prompt in (b"explain the checks\n", b"1"):
        result = subprocess.run([mint, "--shell", "--permission-mode", "yolo", "--verify", "auto", "--json"],
                                cwd=root, env=env, capture_output=True, input=prompt, timeout=5)
        assert result.returncode != 0 and not server.calls and b"Verification>" not in result.stderr, result
        error = json.loads(result.stdout)["error"]
        assert "Multiple verification checks" in error and "cargo" in error and "pytest" in error, error

    # A trusted preference selects a discovered ID only. An untrusted one cannot skip the menu.
    # 受信任的偏好只能选择已发现的命令编号，未受信任的偏好不能跳过菜单。
    project = root / "menu"
    (project / ".mint").mkdir(parents=True)
    (project / "pytest.ini").touch()
    (project / "Cargo.toml").touch()
    settings = project / ".mint/settings.json"
    settings.write_text('{"verification":"pytest"}')
    server.replies = [answer("candidate")]
    with approval_process(args, project, env) as (master, proc):
        assert "cargo test" in read_until(master, "Verification> ") and not server.calls
        send_line(master, "1")
        assert "cargo test" in read_until(master, "Run this command? [run/N] ")
        send_line(master, "no")
        proc.communicate(timeout=5)
        assert proc.returncode == 1 and len(server.calls) == 1
    server.calls, server.replies = [], [answer("candidate")]
    trusted = [mint, "--trust-project", *args[1:]]
    with approval_process(trusted, project, env) as (master, proc):
        shown = read_until(master, "Run this command? [run/N] ")
        assert "Verification>" not in shown and "python3 -m pytest -q" in shown and "project settings.json" in shown
        send_line(master, "no")
        proc.communicate(timeout=5)
        assert proc.returncode == 1 and len(server.calls) == 1
    server.calls, server.replies = [], []
    settings.write_text('{"verification":"missing"}')
    with approval_process(trusted, project, env) as (_, proc):
        proc.communicate(timeout=5)
        assert proc.returncode != 0 and not server.calls
    server.replies = [answer("verified")]
    check = "printf '100%% tests passed, 0 tests failed out of 9\\n'"
    with terminal() as (master, slave), terminal_process([mint, "--shell", "--verify", check], root, env, slave) as proc:
        read_until(master)
        send_line(master, "/stream off")
        read_until(master)
        send_line(master, "check")
        read_until(master, "Run this command? [run/N] ")
        send_line(master, "run")
        shown = read_until(master)
        assert "CTest reported  total=9  failed=0" in shown and "verified" in shown, shown
        send_line(master, "/exit")
        assert proc.wait(timeout=5) == 0


if __name__ == "__main__":
    run_scripted(test_execution)
