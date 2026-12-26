"""Check streaming and cancellation with a pseudo-terminal and a loopback server.
用伪终端和本地回环服务器验证流式显示与取消。
"""

from functools import partial
from http.server import BaseHTTPRequestHandler
import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading

from support.cli import responses_env
from support.loopback import ThreadingHTTPServer, serving
from support.responses import answer_body, call
from support.terminal import read_until, send_line, terminal, terminal_process

CALL = call("note", "read_file", path="note.txt", offset=None, limit=None)


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def event(self, data):
        self.wfile.write(("data: " + json.dumps(data, ensure_ascii=False) + "\n\n").encode())
        self.wfile.flush()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append(body)
        last = body["input"][-1]
        question = last.get("content")
        if "guidance-probe-17" in str(body) and question != "delayed tool":
            question = "plain"
        if question == "wait":
            self.server.waiting.set()
            self.server.released.wait(12)
            return
        if question == "child wait":
            self.server.child_waiting.set()
            self.server.child_stop.wait(12)
            return
        if question in ("delayed tool", "delayed answer"):
            self.server.tool_pending.set()
            if not self.server.allow_tool.wait(12):
                return
            question = "tool" if question == "delayed tool" else "plain"
        self.send_response(401 if question == "unauthorized" else 200)
        if question in ("plain", "fallback"):
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(json.dumps(answer_body("普通回复")).encode())
            return

        self.send_header("Content-Type", "Text/Event-Stream; charset=utf-8")
        self.end_headers()
        if question == "investigate":
            response = answer_body("delegating")
            response["output"].extend([
                dict(CALL, name="delegate_task", call_id="child", arguments=json.dumps({"task": "child wait"})),
                CALL])
            self.event({"type": "response.completed", "response": response})
            return
        if question == "race":
            self.server.racing.set()
            self.server.finish_race.wait(10)
            self.event({"type": "response.completed", "response": answer_body("unsaved-answer")})
            return
        if question == "linger":
            self.event({"type": "response.completed", "response": answer_body("finished")})
            self.server.close_stream.wait(10)
            return
        if question == "oversized":
            try:
                for _ in range(257):
                    self.wfile.write(b":" + b"." * 65533 + b"\n\n")
            except ConnectionError:
                pass
            return
        if question == "unauthorized":
            self.event({"type": "response.output_text.delta", "delta": "private-server-error"})
            return
        if question in ("error", "response.failed", "response.incomplete"):
            self.event({"type": question, "message": "private-server-error"})
            return
        if question == "malformed":
            self.wfile.write(b"data: {private-server-error\n\n")
            return
        if question in ("unframed", "overrun"):
            response = answer_body("private-preview")
            response["output"].append(CALL)
            event = {"type": "response.completed", "response": response}
            if question == "unframed":
                # A valid JSON payload with no event delimiter must not authorize a tool.
                # 尾部缺少事件分隔符时，即使 JSON 完整也不能执行工具。
                self.wfile.write(("data: " + json.dumps(event) + "\n").encode())
            else:
                response["usage"] = {"output_tokens_details": {"reasoning_tokens": 4097}}
                self.event(event)
            return
        if question == "plan":
            response = answer_body("planning")
            steps = [{"step": "检查文件", "status": "in_progress"},
                     {"step": "Run checks", "status": "pending"}]
            response["output"].extend([
                dict(CALL, call_id="start", name="update_plan",
                     arguments=json.dumps({"steps": steps, "explanation": None})),
                CALL, dict(CALL, call_id="repeat")])
            self.event({"type": "response.completed", "response": response})
            return
        if question in ("tool", "truncated"):
            self.event({"type": "response.function_call_arguments.delta", "delta": "private-arguments"})
            self.event({"type": "response.output_item.done", "item": CALL})
            if question == "truncated":
                self.wfile.write(b"data: [DONE]\r\n\r\n")
                return
            self.event({"type": "response.output_text.delta", "delta": "checking"})
            response = answer_body("checking")
            response["output"].append(CALL)
            self.event({"type": "response.completed", "response": response})
            return
        if last.get("type") == "function_call_output":
            self.event({"type": "response.completed", "response": answer_body("tool complete")})
            return
        parts = {"first": ("提前", "显示"), "interrupt": ("中断片段",), "resume": ("已恢复",)}[question]
        for part in parts:
            self.event({"type": "response.output_text.delta", "delta": part,
                        "output_index": 0, "content_index": 0})
            # Hold the stream open until the terminal sees the delta or handles SIGINT.
            # 等终端显示首段文字或处理完 SIGINT，再放行相应的响应。
            if part == "提前" and not self.server.visible.wait(12):
                return
            if question == "interrupt":
                self.server.cancelled.wait(12)
                return
        self.event({"type": "response.completed", "response": answer_body("".join(parts))})


def cancel_one_shot(mint, root, env, server):
    def snapshots():
        return {path: path.read_bytes() for path in (Path(root) / ".mint").rglob("*.json")}

    # Cancel while the provider holds the first reply. Neither create nor advance a saved session.
    # 模型服务尚未返回首次响应时取消，不能新建会话或更新已保存的会话。
    before = snapshots()
    server.released.clear()
    try:
        for args in ((), ("--session", "demo"), ("--session", "fresh"), ("--delegate",)):
            server.waiting.clear()
            count = len(server.requests)
            with subprocess.Popen([mint, *args, "wait"], cwd=root, env=env, stdin=subprocess.DEVNULL,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, encoding="utf-8") as process:
                try:
                    assert server.waiting.wait(5), args
                    process.send_signal(signal.SIGINT)
                    output, log = process.communicate(timeout=4)
                finally:
                    if process.poll() is None:
                        process.kill()
            assert process.returncode == 1 and not output, (args, process.returncode, output, log)
            assert "Cancelled." in log and "Requests 1/8" in log and "usage unconfirmed" in log, log
            assert len(server.requests) == count + 1
            request = server.requests[-1]
            assert not request.get("stream") and (len(request["input"]) > 1) == ("demo" in args)
            assert ("delegate_task" in {tool["name"] for tool in request["tools"]}) == ("--delegate" in args)
            assert snapshots() == before
    finally:
        server.released.set()


def exercise(mint, root, server, master, slave):
    until = partial(read_until, master)

    def local(command):
        count = len(server.requests)
        send_line(master, command)
        result = until()
        assert len(server.requests) == count
        return result

    def check_usage(output, requests=1):
        # /usage repeats the last turn and shows the running total without contacting the server.
        # /usage 在本地重显上轮和累计用量，无需请求服务。
        repeated = local("/usage")
        assert "Run  " in repeated and "No run limit" in repeated, repeated
        for field in (f"Requests {requests}/8", f"Input {1000 * requests}/100000",
                      f"Cached {400 * requests} (40.0%)", f"Output {100 * requests}/8192",
                      f"$0.{930 * requests:06d}"):
            assert field in output and field in repeated, (field, output, repeated)

    env = responses_env(root, server, PATH=str(root), OPENAI_API_KEY="fake-repl-key")
    (Path(root) / "note.txt").write_text("file-evidence", encoding="utf-8")
    with terminal_process([mint], root, env, slave) as process:
        until()
        # Subcommands stay local, including invalid arguments and disabled workspace actions.
        # 子命令在本地处理，参数无效或工作区操作被禁用时也不发送模型请求。
        skill = Path(root) / ".mint" / "skills" / "demo-skill"
        skill.mkdir(parents=True)
        (skill / "SKILL.md").write_text("Local test skill\n", encoding="utf-8")
        assert "Activated skill" in local("/skill   use\t demo-skill")
        assert "already active" in local("/skill use demo-skill")
        assert "project, active" in local("/skills")
        assert "Use /skill" in local("/skill drop demo-skill extra")
        assert "Deactivated skill" in local("/skill drop demo-skill")
        assert "active" not in local("/skills")
        assert "Unknown command" in local("/unknown")
        disabled = local("/jobs run echo unexpected")
        assert "Shell commands disabled" in disabled or "unavailable in this build" in disabled, disabled
        assert "No MCP servers connected." in local("/mcp")
        assert "No LSP servers connected." in local("/lsp")
        assert "No queued attachments." in local("/attach list")
        png = Path(root) / "demo.png"
        png.write_bytes(b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR")
        assert "Attached demo.png" in local(f"/attach {png}")
        assert "demo.png (image/png" in local("/attach")
        assert "Question not sent" in local("read @missing-draft.cpp")
        assert "demo.png (image/png" in local("/attach list")
        assert "Pending attachments cleared" in local("/new")
        assert "No queued attachments." in local("/attach list")
        assert "Attached demo.png" in local(f"/attach {png}")
        assert "Cleared queued attachments." in local("/attach clear")
        assert "No queued attachments." in local("/attach")
        bang_disabled = local("!echo hi")
        assert "Shell commands disabled" in bang_disabled, bang_disabled
        initial = local("/context")
        assert "History 0 exchanges" in initial and "Target 65536 bytes" in initial and "No request prepared" in initial
        assert "Window 32768 tokens (fallback)" in initial and "Replay 0 (auto)" in initial, initial
        assert "Output reserve" in initial and "Usable input" in initial and "(80%)" in initial and "(50%)" in initial
        models = local("/models")
        assert "mint-test (Responses)" in models and "disabled" in models and "fake-repl-key" not in models
        send_line(master, "first")
        early = until("提前")
        server.visible.set()
        output = early + until()
        assert "提前显示" in output and output.count("提前") == output.count("显示") == 1, output
        check_usage(output)
        context = local("/context")
        encoded = json.dumps(server.requests[0], ensure_ascii=False, separators=(",", ":")).encode()
        assert "History 1 exchange" in context and f"Context {len(encoded)} bytes" in context
        assert "Removed 0 bytes" in context
        assert "Saved demo" in local("/save demo")
        assert "提前显示" in local("/history")
        assert "demo  turns=1" in local("/sessions")
        saved, = (Path(root) / ".mint").rglob("*.json")
        before = saved.read_bytes()

        send_line(master, "interrupt")
        until("中断片段")
        process.send_signal(signal.SIGINT)
        interrupted = until(timeout=4)
        assert "Cancelled." in interrupted, interrupted
        server.cancelled.set()
        assert saved.read_bytes() == before

        send_line(master, "resume")
        resumed = until()
        assert resumed.count("已恢复") == 1, resumed
        assert all(body["stream"] is True for body in server.requests)
        history = server.requests[2]["input"]
        assert [(m["role"], m["content"]) for m in history] == [
            ("user", "first"), ("assistant", "提前显示"), ("user", "resume")]

        send_line(master, "/stream off")
        until()
        send_line(master, "plain")
        plain = until()
        assert plain.count("普通回复") == 1, plain
        check_usage(plain)
        assert len(server.requests) == 4 and server.requests[3].get("stream", False) is False
        cache_key = server.requests[0]["prompt_cache_key"]
        assert cache_key and all(r["prompt_cache_key"] == cache_key for r in server.requests)
        send_line(master, "/stream on")
        assert "Streaming on." in until()

        # Cancel before the first response byte, when the write callback cannot help.
        # 在第一个响应字节到达前取消，此时接收回调还没有机会运行。
        send_line(master, "wait")
        assert server.waiting.wait(5)
        process.send_signal(signal.SIGINT)
        assert "Cancelled." in until(timeout=4)
        server.released.set()

        for prompt, expected in [("unauthorized", "401"), ("truncated", "before completion"),
                                 ("unframed", "before completion"), ("overrun", "Reported usage exceeded"),
                                 ("malformed", "Invalid JSON"), ("error", "failed"),
                                 ("response.failed", "failed"), ("response.incomplete", "incomplete")]:
            count = len(server.requests)
            send_line(master, prompt)
            output = until()
            assert expected in output and "private-" not in output and "read_file" not in output, output
            assert len(server.requests) == count + 1
        send_line(master, "fallback")
        assert until().count("普通回复") == 1
        assert server.requests[-1]["stream"] is True
        assert [m["content"] for m in server.requests[-1]["input"] if m["role"] == "user"] == [
            "first", "resume", "plain", "fallback"]

        send_line(master, "tool")
        output = until()
        assert "private-" not in output and output.count("checking") == 1, output
        assert output.count("read_file note.txt  ok") == 1 and output.count("tool complete") == 1, output
        check_usage(output, requests=2)
        replay = server.requests[-1]["input"]
        assert replay[-2] == CALL and replay.count(CALL) == 1
        assert replay[-1] == {"type": "function_call_output", "call_id": "note", "output": "1: file-evidence\n"}

        send_line(master, "linger")
        assert "finished" in until(timeout=4)
        server.close_stream.set()
        send_line(master, "oversized")
        assert "exceeds 16 MiB" in until(timeout=10)

        # Check for a newer revision both before a request and during an in-flight answer.
        # 分别验证请求发出前和生成答案期间，另一进程更新会话的情况。
        def advance():
            subprocess.run([mint, "--resume", "demo", "plain"], cwd=root, env=env,
                           check=True, timeout=5, capture_output=True)
            return saved.read_bytes()

        advance()
        assert "changed in another process" in local("stale")
        assert "Resumed demo" in local("/resume demo")
        send_line(master, "race")
        assert server.racing.wait(5)
        other = advance()
        server.finish_race.set()
        result = until()
        assert "unsaved-answer" in result and "not saved" in result, result
        assert saved.read_bytes() == other
        assert "already exists" in local("/save demo")
        assert "unsaved-answer" in local("/history")
        assert "Saved branch" in local("/save branch")
        assert "Autosave off" in local("/new")
        assert local("/context") == initial
        assert "No completed" in local("/history")
        assert "Resumed demo" in local("/resume demo")
        assert "No request prepared" in local("/context")
        assert "unsaved-answer" not in local("/history")
        assert "No questions yet" in local("/usage")
        assert "Resumed branch" in local("/resume branch")
        assert "unsaved-answer" in local("/history")
        local("/clear")
        assert "branch" in local("/sessions")
        # Inspect and clear a named plan locally. A stale writer cannot clear another revision.
        # 在本地查看、清除命名计划。过期写入方不能清除其他进程更新后的计划。
        assert "No plan." in local("/plan")
        send_line(master, "plan")
        planned = until()
        assert "Plan 0/2" in planned and "检查文件" in planned and "Unfinished steps" in planned
        assert planned.count("[task 1] read_file") == 2
        assert "ok=1 failed=0 reused=1" in local("/plan")
        assert "Saved work" in local("/save work")
        local("/new")
        assert "No plan." in local("/plan")
        assert "Resumed work" in local("/resume work")
        assert "ok=1 failed=0 reused=1" in local("/plan")
        subprocess.run([mint, "--resume", "work", "plain"], cwd=root, env=env, check=True,
                       timeout=5, capture_output=True)
        assert "changed in another process" in local("/plan clear")
        assert "检查文件" in local("/plan")
        local("/resume work")
        assert "Plan cleared" in local("/plan clear")
        assert "No plan." in local("/plan")
        local("/resume work")
        assert "No plan." in local("/plan") and "tool complete" in local("/history")
        send_line(master, "/exit")
        process.wait(timeout=5)
        assert process.returncode == 0
        cancel_one_shot(mint, root, env, server)

    # A cancelled buffered child stops the pending parent tools. The next turn can stream again.
    # 取消非流式子代理后不再运行待执行的主代理工具，下一轮仍可流式输出。
    env.update(MINT_SUBAGENT_MODEL="worker-test", MINT_SUBAGENT_PRICE_PER_MTOK="1,0.1,3")
    with terminal_process([mint, "--delegate"], root, env, slave) as process:
        assert "subagents enabled" in until()
        assert "worker-test (Responses)" in local("/models")
        previous = len(server.requests)
        send_line(master, "investigate")
        assert server.child_waiting.wait(5)
        process.send_signal(signal.SIGINT)
        log = until(timeout=5)
        server.child_stop.set()
        assert "Cancelled." in log and "Requests 2/8" in log and "usage unconfirmed" in log
        assert "read_file" not in log and "child wait" not in log
        assert len(server.requests) == previous + 2
        assert server.requests[-2]["stream"] and not server.requests[-1].get("stream")
        assert [req["model"] for req in server.requests[-2:]] == ["mint-test", "worker-test"]
        assert "No completed" in local("/history") and "Includes 1 subagent" in local("/usage")
        send_line(master, "resume")
        log = until()
        assert "已恢复" in log and "Requests 1/8" in log and "Includes" not in log
        assert server.requests[-1]["stream"] and server.requests[-1]["input"] == [{"role": "user", "content": "resume"}]
        rewound = local("/rewind")
        assert "Rewound 1 exchange(s). 0 retained." in rewound, rewound
        assert "No completed" in local("/history")
        send_line(master, "/exit")
        process.wait(timeout=5)
        assert process.returncode == 0


def shared_history(mint, root, server):
    home = Path(root).resolve() / "shared-home"
    env = responses_env(root, server, MINT_HOME=str(home), TERM="dumb")
    first, second = Path(root) / "first", Path(root) / "second"
    first.mkdir()
    second.mkdir()
    before = len(server.requests)
    with terminal() as (a, sa), terminal() as (b, sb), \
            terminal_process([mint], first, env, sa) as pa, terminal_process([mint], second, env, sb) as pb:
        # Both shells load the same empty history before either appends a line.
        # 两个终端都在首次写入前加载同一份空历史，验证旧快照不会覆盖另一端的写入。
        read_until(a)
        read_until(b)
        for terminal_id, command in ((a, "/version"), (b, "/budget"), (a, "/context"), (b, "/connect google")):
            send_line(terminal_id, command)
            read_until(terminal_id)
        send_line(a, "/exit")
        send_line(b, "/exit")
        assert pa.wait(timeout=5) == 0 and pb.wait(timeout=5) == 0
    history = home / "history"
    saved = history.read_bytes()
    assert saved.decode().splitlines() == ["/version", "/budget", "/context"], saved

    with terminal() as (master, slave), terminal_process([mint, "--no-history"], first, env, slave) as process:
        read_until(master)
        send_line(master, "/recall version")
        assert "No matching input." in read_until(master)
        send_line(master, "/usage")
        read_until(master)
        send_line(master, "/recall usage")
        output = read_until(master)
        assert "Previous input (not sent)" in output and "/usage" in output, output
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    assert history.read_bytes() == saved and len(server.requests) == before


def turn_controls(mint, root, server):
    env = responses_env(root, server, TERM="dumb")
    with terminal() as (master, slave), terminal_process([mint], root, env, slave) as process:
        until = partial(read_until, master)
        assert "/queue TEXT" in until()
        send_line(master, "/view compact")
        assert "Compact tools" in until()
        send_line(master, "/preview inspect @note.txt")
        assert "Local preview" in until()
        before = len(server.requests)
        send_line(master, "delayed tool")
        assert server.tool_pending.wait(5)
        send_line(master, "/pause")
        until("Pause requested")
        server.allow_tool.set()
        paused = until("Paused. /go")
        assert "read_file" not in paused and len(server.requests) == before + 1, paused

        # Queue and drop prompts while paused. The tool and both retained prompts must run in order.
        # 暂停时添加和清空待处理问题。恢复后工具和保留的两个问题必须按顺序运行。
        for command, marker in (("/queue discard", "Queued follow-up 1"), ("/drop", "Queue cleared."),
                                ("/queue /exit", "No slash commands."), ("/queue resume", "Queued follow-up 1"),
                                ("/queue plain", "Queued follow-up 2")):
            send_line(master, command)
            until(marker)
        assert len(server.requests) == before + 1
        send_line(master, "/go")
        log = until()
        assert "Resumed." in log and "tool complete" in log and log.count("Queued question") == 2, log
        assert "已恢复" in log and "普通回复" in log, log
        actions = [body["input"][-1] for body in server.requests[before + 1:]]
        assert actions[0]["type"] == "function_call_output", actions
        assert [action["content"] for action in actions[1:]] == ["resume", "plain"], actions

        send_line(master, "/view full")
        assert "Full tool" in until()
        # Pausing during the final answer must also hold back the next queued question.
        # 在最终回答过程中暂停，下一条排队问题也必须等待恢复。
        server.tool_pending.clear()
        server.allow_tool.clear()
        before = len(server.requests)
        send_line(master, "delayed answer")
        assert server.tool_pending.wait(5)
        send_line(master, "/queue resume")
        send_line(master, "/pause")
        until("Pause requested")
        server.allow_tool.set()
        assert "普通回复" in until("Paused. /go") and len(server.requests) == before + 1
        send_line(master, "/go")
        assert "已恢复" in until() and len(server.requests) == before + 2

        # A local failure on the second prompt also stops the third before any request.
        # 第二个问题在本地处理失败时，第三个问题也不能发出请求。
        server.tool_pending.clear()
        server.allow_tool.clear()
        before = len(server.requests)
        send_line(master, "delayed tool")
        assert server.tool_pending.wait(5)
        send_line(master, "/queue read @missing.txt")
        send_line(master, "/queue resume")
        until("Queued follow-up 2")
        server.allow_tool.set()
        log = until()
        assert "tool complete" in log and "Question not sent." in log and "Follow-ups dropped." in log, log
        assert "已恢复" not in log and len(server.requests) == before + 2, log

        server.waiting.clear()
        server.released.clear()
        before = len(server.requests)
        send_line(master, "wait")
        assert server.waiting.wait(5)
        send_line(master, "/queue discard")
        until("Queued follow-up 1")
        send_line(master, "/cancel")
        log = until()
        server.released.set()
        assert "Cancelled." in log and "Follow-ups dropped." in log, log
        send_line(master, "resume")
        assert "已恢复" in until() and len(server.requests) == before + 2

        # Guidance supersedes a pending tool request in this turn. It is never a separate shell action.
        # 本轮引导应取代待执行的工具请求，不得变成本地命令。
        server.tool_pending.clear()
        server.allow_tool.clear()
        before = len(server.requests)
        send_line(master, "delayed tool")
        assert server.tool_pending.wait(5)
        send_line(master, "/queue !echo blocked")
        until("No shell shortcuts.")
        send_line(master, "/steer guidance-probe-17")
        until("Guidance pending")
        server.allow_tool.set()
        output = until()
        assert "Applying guidance" in output and "普通回复" in output, output
        assert len(server.requests) == before + 2 and "guidance-probe-17" in str(server.requests[-1])
        send_line(master, "/history")
        assert "guidance-probe-17" in until()
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as root, ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server:
        server.requests = []
        server.visible, server.cancelled = threading.Event(), threading.Event()
        server.waiting, server.released = threading.Event(), threading.Event()
        server.tool_pending, server.allow_tool = threading.Event(), threading.Event()
        server.child_waiting, server.child_stop = threading.Event(), threading.Event()
        server.close_stream = threading.Event()
        server.racing, server.finish_race = threading.Event(), threading.Event()
        with serving(server), terminal() as (master, slave):
            try:
                mint = Path(sys.argv[1]).resolve()
                exercise(mint, root, server, master, slave)
                shared_history(mint, root, server)
                turn_controls(mint, root, server)
            finally:
                server.visible.set()
                server.cancelled.set()
                server.released.set()
                server.allow_tool.set()
                server.child_stop.set()
                server.close_stream.set()
                server.finish_race.set()
