"""Exercise command approvals and replay through a terminal and a loopback model.
通过伪终端和本地回环模型验证命令审批和结果回放。
"""

import json
import os
import signal
import subprocess
import time

from support.cli import responses_env
from support.approvals import EDIT, NEW, OLD, approval_process, confirm
from support.loopback import run_scripted
from support.responses import MESSAGE, call, check_replay, check_request, completed
from support.terminal import read_until, send_line, terminal


def shell(name, command, timeout=None):
    return call(name, "run_command", command=command, timeout_seconds=timeout)


def test_shell(mint, root, server):
    env = responses_env(root, server, PATH=os.defpath)
    server.calls, server.replies = [], []
    piped = subprocess.run([mint, "--shell", "verify"], env=env, cwd=root, input=b"run\n",
                           capture_output=True, timeout=5)
    assert piped.returncode != 0 and not server.calls, piped

    def invoke(items, *choices, options=("--shell",), queued=False, interrupt=False):
        server.calls, server.replies = [], [completed(*items), completed(MESSAGE)]
        args = [mint, *options, "verify"]
        with approval_process(args, root, env, b"run\n" if queued else b"") as (master, process):
            proposals = [item for item in items if item["name"] in ("edit_file", "run_command")]
            for item, choice in zip(proposals, choices):
                confirm(master, root, item)
                send_line(master, choice)
            if interrupt:
                # Wait for the shell to start before cancelling the turn.
                # 等命令启动后再取消本轮提问。
                deadline = time.monotonic() + 5
                while not (root / "started").exists():
                    assert time.monotonic() < deadline and process.poll() is None
                    time.sleep(0.02)
                process.send_signal(signal.SIGINT)
            stdout, _ = process.communicate(timeout=5)
            if interrupt:
                assert process.returncode != 0 and not stdout and len(server.calls) == 1
                return
            assert process.returncode == 0 and stdout == b"found it\n", stdout

        for request in server.calls:
            check_request(*request)
        first, second = [body for _, _, body in server.calls]
        tools = {t["name"]: t for t in first["tools"]}
        assert ("run_command" in tools) == ("--shell" in options)
        assert ("edit_file" in tools) == ("--edit" in options)
        if "--shell" in options:
            key = "mint-edit-shell-v1" if "--edit" in options else "mint-shell-v1"
            assert first["prompt_cache_key"] == key
            params = tools["run_command"]["parameters"]
            assert set(params["required"]) == {"command", "timeout_seconds", "cwd"}
            timeout = params["properties"]["timeout_seconds"]
            assert timeout["minimum"] == 1 and timeout["maximum"] == 600
        for field in ("instructions", "tools", "prompt_cache_key"):
            assert first[field] == second[field]
        return check_replay(first["input"], second["input"], items)

    # Neither an edit grant nor a previous session authorizes shell commands.
    # 编辑权限和已保存的会话均不能自动授权执行命令。
    marker = root / "calls"
    append = shell("append", "printf x >> calls")
    for options in ((), ("--edit",)):
        assert invoke([append], options=options)["append"].startswith("Tool error:")
    for choice in ("", "y", "yes", "RUN"):
        assert invoke([append], choice, queued=True)["append"].startswith("Tool error:")
    assert not marker.exists()
    repeated = invoke([append, dict(append, call_id="again")], "run", "n",
                      options=("--shell", "--session", "verify"))
    assert "Exit code: 0" in repeated["append"] and repeated["again"].startswith("Tool error:")
    assert invoke([append], options=("--resume", "verify"))["append"].startswith("Tool error:")
    assert marker.read_text() == "x"

    invalid = [shell("low", "true", 0), shell("high", "true", 601)]
    invalid.extend(shell(f"bad{i}", cmd) for i, cmd in enumerate(
        ["true\rtrue", " ", "x" * 16385, "printf \x00", "echo \x1b[2J", "echo \u202eabc"]))
    assert all(text.startswith("Tool error:") for text in invoke(invalid).values())

    # Invalid bytes and a split multibyte character must not break the next JSON request.
    # 非法字节和被截断的多字节字符不能破坏下一次 JSON 请求。
    (root / "log").write_bytes(b"begin\0\xff\x1b" + b"a" * 4081 + "界".encode() + b"." * 6000 + b"end")
    log = invoke([shell("log", "printf '测试'; cat log")], "run")["log"]
    assert "测试begin???" in log and "[output truncated]" in log and log.endswith("end")
    assert len(log.encode()) < 8400

    # Even a failed command can change the files behind previously cached reads.
    # 命令即使执行失败，也可能修改此前读取并缓存的文件。
    note = root / "note.txt"
    note.write_text("initial\n")
    read = call("before", "read_file", path="note.txt")
    fail = shell("fail", f"echo {OLD} > note.txt; echo stdout; echo stderr >&2; exit 7", 12)
    outputs = invoke([read, fail, dict(read, call_id="after")], "run")
    assert "initial" in outputs["before"] and OLD in outputs["after"], outputs
    assert outputs["fail"].startswith("Tool error:")
    assert all(part in outputs["fail"] for part in ("Exit code: 7", "stdout", "stderr")), outputs

    verify = shell("verify", f'test "$(cat note.txt)" = {NEW} && echo verified')
    outputs = invoke([EDIT, verify], "y", "run", options=("--edit", "--shell"))
    assert note.read_text() == NEW + "\n" and "verified" in outputs["verify"], outputs
    assert "Exit code: 0" in outputs["verify"]

    result = invoke([shell("slow", "sleep 10", 1)], "run")["slow"]
    assert result.startswith("Tool error:") and "timed out" in result, result
    invoke([shell("stop", "echo ready > started; exec sleep 10")], "run", interrupt=True)

    # Enabling edits and commands for the parent cannot grant approvals to a child.
    # 主代理获得编辑和命令权限后，子代理依然无法使用审批功能。
    job = call("job", "delegate_task", task="review the build")
    create = call("create", "create_file", path="child.txt", content="unapproved")
    server.calls, server.replies = [], [
        completed(job), completed(append, create), completed(MESSAGE), completed(MESSAGE)]
    with terminal() as (master, slave):
        result = subprocess.run([mint, "--edit", "--delegate", "--shell", "review"],
                                env=env, cwd=root, stdin=slave, stderr=slave, stdout=subprocess.PIPE, timeout=5)
        assert result.returncode == 0 and result.stdout == b"found it\n"
    parent, child, report, final = [body for _, _, body in server.calls]
    assert {"delegate_task", "edit_file", "run_command"} <= {item["name"] for item in parent["tools"]}
    assert {item["name"] for item in child["tools"]} == {"list_files", "find_files", "read_file", "search"}
    output = check_replay(child["input"], report["input"], [append, create])
    assert all(text == "Tool error: Unknown tool" for text in output.values())
    assert check_replay(parent["input"], final["input"], [job]) == {"job": "found it"}
    assert marker.read_text() == "x" and not (root / "child.txt").exists()

    # Reject --sandbox without --shell.
    # 未启用 --shell 时拒绝 --sandbox。
    no_shell = subprocess.run([mint, "--sandbox", "read-only", "verify"], env=env, cwd=root,
                              input="", capture_output=True, encoding="utf-8", timeout=5)
    assert no_shell.returncode != 0 and "--shell" in no_shell.stderr

    # Verify OS-level sandbox policy preview and write isolation when available.
    # 平台支持沙箱时验证策略预览和越界写入拦截。
    doctor = subprocess.run([mint, "--doctor"], env=env, cwd=root, input="",
                            capture_output=True, encoding="utf-8", timeout=10)
    if "Shell sandbox  unavailable" not in doctor.stdout:
        outside = root.parent / f"mint-sb-outside-{os.getpid()}"
        if outside.exists():
            outside.unlink()
        try:
            ro_cmd = shell("ro", f"touch inside-ro 2>/dev/null || echo blocked")
            server.calls, server.replies = [], [completed(ro_cmd), completed(MESSAGE)]
            with approval_process([mint, "--shell", "--sandbox", "read-only", "verify"], root, env) as (master, proc):
                shown = read_until(master, "Run this command? [run/N] ")
                assert "Policy: read-only" in shown, shown
                send_line(master, "run")
                out, _ = proc.communicate(timeout=5)
                assert proc.returncode == 0 and out == b"found it\n"
            assert not (root / "inside-ro").exists()
            ww_cmd = shell("ww", f"touch inside-ww && (touch '{outside}' 2>/dev/null && echo leaked || echo blocked)")
            server.calls, server.replies = [], [completed(ww_cmd), completed(MESSAGE)]
            with approval_process([mint, "--shell", "--sandbox", "workspace-write", "verify"], root, env) as (master, proc):
                shown = read_until(master, "Run this command? [run/N] ")
                assert "Policy: workspace-write" in shown, shown
                send_line(master, "run")
                out, _ = proc.communicate(timeout=5)
                assert proc.returncode == 0 and out == b"found it\n"
            assert (root / "inside-ww").exists() and not outside.exists()
            second = server.calls[1][2]["input"]
            assert second[-1]["type"] == "function_call_output"
            assert "blocked" in second[-1]["output"] and "leaked" not in second[-1]["output"]
        finally:
            if outside.exists():
                outside.unlink()

    # Verify settings.json deny/allow command rules (with --trust-project) and --cwd.
    # 验证 settings.json 的命令拒绝/放行规则（需 --trust-project）以及 --cwd 目录参数。
    proj_dir = root / "external-proj"
    (proj_dir / ".mint").mkdir(parents=True)
    (proj_dir / ".mint" / "settings.json").write_text(json.dumps({
        "permissions": {
            "deny_commands": ["echo denied"],
            "allow_commands": ["echo allowed"],
        }
    }), encoding="utf-8")
    deny_cmd = shell("d1", "echo denied now")
    allow_cmd = shell("a1", "echo allowed now")
    server.calls, server.replies = [], [completed(deny_cmd, allow_cmd), completed(MESSAGE)]
    with terminal() as (master, slave):
        ruled = subprocess.run([mint, "--shell", "--trust-project", "--cwd", str(proj_dir), "check rules"],
                               env=env, cwd=root, stdin=slave, stderr=slave, stdout=subprocess.PIPE, timeout=10)
        assert ruled.returncode == 0 and ruled.stdout == b"found it\n", ruled
    outputs = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [deny_cmd, allow_cmd])
    assert "permission deny rule" in outputs["d1"], outputs["d1"]
    assert "allowed now" in outputs["a1"], outputs["a1"]

    # Session commands are exact, revocable and separate from background jobs.
    # 会话命令权限精确匹配、可以撤销，且与后台任务隔离。
    with approval_process([mint, "--shell", "--sandbox", "off"], root, env) as (master, proc):
        read_until(master)

        def local(command):
            send_line(master, command)
            return read_until(master)

        def shortcut(choice, command="printf test"):
            send_line(master, "!" + command)
            prompt = read_until(master, "Run this command? [run/N] ")
            assert "this exact local ! command" in prompt, prompt
            send_line(master, choice)
            return read_until(master)

        def run(question, choice=None):
            server.calls, server.replies = [], [completed(shell("check", "printf test")), completed(MESSAGE)]
            send_line(master, question)
            if choice:
                prompt = read_until(master, "Run this command? [run/N] ")
                assert "this exact command" in prompt
                send_line(master, choice)
            read_until(master)
            assert not server.replies

        assert "Shell sandbox  off  (--sandbox)" in local("/config")
        run("first", "t")
        run("second", "a")
        run("third")
        assert "commands=1" in local("/permissions")
        assert "declined" in shortcut("n")
        send_line(master, "/jobs run printf test")
        assert "this exact background command" in read_until(master, "Run this command? [run/N] ")
        send_line(master, "n")
        read_until(master)
        assert "commands=0" in local("/permissions reset")

        # Local shell grants never apply to the model, including the same command text.
        # 即使命令文本完全相同，本地 Shell 授权也不应传给模型。
        assert "Exit code: 0" in shortcut("t")
        assert "Exit code: 0" in shortcut("a")
        assert "Exit code: 0" in local("!printf test")
        rights = local("/permissions")
        assert "commands=0" in rights and "local=1" in rights, rights
        run("still requires approval", "n")
        assert "local=0" in local("/permissions reset")
        assert "declined" in shortcut("n")

        # Large local output stays out of the model's spill archive.
        # 本地大段输出不进入模型可访问的输出归档。
        out = shortcut("run", "printf '%09000d' 0")
        assert "output truncated" in out and "spill_id" not in out, out
        server.calls = []
        server.replies = [completed(call("private", "read_spill", id="spill-1", offset=0, limit=256)),
                          completed(MESSAGE)]
        local("read a missing spill")
        assert len(server.calls) == 2 and not server.replies, server.calls
        assert "Unknown or expired spill ID" in str(server.calls[-1][2]["input"])
        send_line(master, "/exit")
        proc.communicate(timeout=5)
        assert proc.returncode == 0


if __name__ == "__main__":
    run_scripted(test_shell)
