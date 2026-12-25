"""Check opt-in trace output and local trace browsing without a live provider.
通过本地模拟服务验证按需输出执行轨迹及离线回看。
"""

import json
import re

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import KEY, REASONING, answer, call, completed
from support.terminal import read_until, send_line, terminal, terminal_process


def test_trace(mint, root, server):
    env = responses_env(root, server)
    (root / "private-note.txt").write_text("private-evidence", encoding="utf-8")
    read = call("private-id", "read_file", path="private-note.txt")
    unknown = call("private-id-2", "private-unknown", command="private-argument")
    tools = completed(dict(REASONING, encrypted_content="private-replay"), read, unknown)
    final = answer("private-answer")

    def once(*replies, flags=()):
        return run_cli(mint, root, server, *flags, "private-question", env=env, replies=replies)

    def check_trace(trace):
        for field in ("Trace #1", "read_file", "Inference", "Budget", "ms", "completed", "$0.001860"):
            assert field in trace, trace
        assert "private-" not in trace and KEY not in trace, trace

    plain = once(tools, final)
    assert plain.returncode == 0 and plain.stdout == "private-answer\n" and "Trace #" not in plain.stderr
    original = server.calls
    traced = once(tools, final, flags=("--trace",))
    assert traced.returncode == 0 and traced.stdout == plain.stdout, traced
    # Trace timing and local IDs must never change the prompt prefix or tool replay.
    # 本地时间和编号不能改变提示词前缀或工具回放内容。
    assert server.calls == original
    # The ordinary tool log can name a path. The trace appended after usage must not.
    # 常规工具日志可以包含路径，用量之后追加的轨迹不得包含路径。
    before, marker, details = traced.stderr.partition("Trace #1")
    assert "Requests 2/8" in before and "$0.001860" in before, traced.stderr
    assert "private-evidence" in str(server.calls[1][2]["input"])
    check_trace(marker + details)
    failed = once((429, {"error": "private-server-error"}), flags=("--trace",))
    assert failed.returncode != 0 and not failed.stdout and "429" in failed.stderr, failed
    _, marker, details = failed.stderr.partition("Trace #1")
    assert marker and "failed" in details.lower() and "private-" not in details, failed.stderr

    with terminal() as (master, slave):
        def send(line, *replies):
            # Local commands get no scripted replies. Even a single request is a test failure.
            # 本地命令没有预设响应，即使只发出一次请求也会导致测试失败。
            server.calls, server.replies = [], list(replies)
            send_line(master, line)
            output = read_until(master)
            assert len(server.calls) == len(replies) and not server.replies, (line, output)
            return output

        with terminal_process([mint], root, env, slave) as process:
            read_until(master)
            assert "No traces." in send("/trace")
            assert "Trace #" not in send("private-first", tools, final)
            check_trace(send("/trace"))
            assert "private-answer" in send("private-second", final)
            assert "Trace #2" in send("/trace")
            check_trace(send("/trace 1"))
            for command in ("/trace bad", "/trace 1 extra", "/trace 0", "/trace 9999"):
                assert "Inference" not in send(command)
            for index in range(3, 8):
                send(f"private-{index}", final)
            listing = send("/trace list")
            assert sorted(re.findall(r"Trace #(\d+)", listing)) == list("234567"), listing
            assert "private-" not in listing and "read_file" not in send("/trace 1")
            send("/trace clear")
            assert "No traces." in send("/trace") and "private-7" in send("/history")
            assert "$0.000930" in send("/usage")
            assert "Saved demo" in send("/save demo")
            send("private-autosave", final)
            saved, = (root / ".mint" / "sessions").rglob("*.json")
            snapshot = saved.read_text(encoding="utf-8")
            assert "trace" not in json.loads(snapshot)
            assert not any(field in snapshot for field in ("duration", "elapsed", "nano_usd"))
            assert "not found" in send("/resume missing")
            assert "Inference" in send("/trace") and "Resumed demo" in send("/resume demo")
            assert "No traces." in send("/trace")
            send("private-last", final)
            send("/new")
            assert "No traces." in send("/trace")
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0


if __name__ == "__main__":
    run_scripted(test_trace)
