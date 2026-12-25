"""Check Windows alternate screens, streaming and controls in a private console.
在独立控制台中验证 Windows 备用屏幕、流式输出和执行中控制。
"""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler
import json
import threading

from support.cli import responses_env
from support.loopback import run_scripted
from support.responses import answer_body, call, completed
from support.windows_console import hidden_runner, launch, screen


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def event(self, event):
        self.wfile.write(("data: " + json.dumps(event) + "\n\n").encode())
        self.wfile.flush()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append(body["input"][-1])
        if not self.server.steps:
            self.send_error(400)
            return
        response, gate, delta = self.server.steps.pop(0)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        if delta:
            self.event({"type": "response.output_text.delta", "delta": delta, "output_index": 0, "content_index": 0})
        if gate:
            entered, release = gate
            entered.set()
            if not release.wait(15):
                return
        if response:
            self.event({"type": "response.completed", "response": response})


@contextmanager
def hold(server, response, *answers, delta=""):
    # Control the exact point of inference without sleeps or a live provider.
    # 精确控制模型响应时机，无需固定休眠或真实服务商。
    entered, release = threading.Event(), threading.Event()
    assert not server.steps
    server.steps = [(response, (entered, release), delta)]
    server.steps.extend((answer_body(text), None, "") for text in answers)
    try:
        yield entered
    finally:
        release.set()


def controls(mint, root, server, env):
    note = root / "note.txt"
    note.write_bytes(b"original\n")
    read = completed(call("read", "read_file", path=note.name))[1]
    with launch([mint, "--edit", "--no-history"], root, env) as cli:
        cli.until("/queue TEXT", prompt=True)
        with hold(server, read, "tool complete", "queued complete") as entered:
            cli.send("delay read")
            assert entered.wait(5)
            cli.send("/pause")
            cli.until("Pause requested")
        cli.until("Paused. /go")
        cli.send("/queue discarded")
        cli.until("Queued follow-up 1")
        cli.send("/drop")
        cli.until("Queue cleared.")
        cli.send("/queue 保留")
        assert len(server.requests) == 1
        cli.send("/go")
        cli.until("queued complete", prompt=True)
        assert len(server.requests) == 3 and server.requests[1]["type"] == "function_call_output"
        assert server.requests[2]["content"] == "保留"

        with hold(server, read, "steering complete") as entered:
            cli.send("change course")
            assert entered.wait(5)
            cli.send("/steer 优先测试")
            cli.until("Guidance pending")
        cli.until("steering complete", prompt=True)
        assert len(server.requests) == 5 and "优先测试" in str(server.requests[-1])

        # The pending "y" must never supply a reply for the subsequent approval dialog.
        # 执行中键入的半行 y 不得传入接下来的审批框。
        edit = completed(call("edit", "edit_file", path=note.name, old_text="original", new_text="changed"))[1]
        with hold(server, edit, "approval complete") as entered:
            cli.send("ask before editing")
            assert entered.wait(5)
            cli.send("y", enter=False)
        cli.until("Apply this change? [y/N]")
        cli.send("")
        cli.until("approval complete", prompt=True)
        assert "declined" in server.requests[-1]["output"].lower() and note.read_bytes() == b"original\n"

        with hold(server, None) as entered:
            cli.send("cancel this")
            assert entered.wait(5)
            cli.send("/queue never sent")
            cli.send("/cancel")
            log = cli.until("Follow-ups dropped.", prompt=True)
            assert "Cancelled." in log and len(server.requests) == 8
        cli.exit()


def fullscreen(mint, root, server, env):
    print("original-buffer-marker", flush=True)
    assert "original-buffer-marker" in screen()
    with launch([mint, "--tui", "--no-history"], root, env) as cli:
        view = cli.until("0 turns", prompt=True)
        assert "original-buffer-marker" not in view and "Full screen unavailable" not in view, view
        cli.send("/help")
        footer = "PgUp/Dn  Esc close"
        first = cli.until(footer)
        assert "Mint help" in first and first.splitlines()[-1].startswith("1/"), first
        cli.send("\0", key=0x22, enter=False)
        page = cli.until(footer, changed_from=first.splitlines()[-1])
        assert "Mint help" in page and not page.splitlines()[-1].startswith("1/"), page

        # Search from the scrolled page and return to the same occurrence after navigating twice.
        # 从滚动后的页面开始搜索，前进和后退各一次后应返回同一匹配处。
        cli.send("//models", enter=False)
        cli.until("Find  /models")
        cli.send("")
        hint = "n/N next  /models"
        match = cli.until(hint).splitlines()[-1]
        cli.send("n", enter=False)
        following = cli.until(hint, changed_from=match).splitlines()[-1]
        cli.send("N", enter=False)
        assert cli.until(hint, changed_from=following).splitlines()[-1] == match
        cli.send("\x1b", key=0x1b, enter=False)
        cli.until("0 turns", prompt=True)

        # The first UTF-8 fragment must be visible before the completion event.
        # 收到完成事件前，首段 UTF-8 文本就应可见。
        with hold(server, answer_body("流式输出"), delta="流式") as entered:
            cli.send("中文问题")
            assert entered.wait(5)
            cli.until("流式")
            cli.send("/queue 未提交", enter=False)
            preview = cli.until("Input  /queue 未提交")
            assert "流式" in preview and "Queued follow-up" not in preview, preview
            cli.send("\x1b", key=0x1b, enter=False)
            cli.until("Streaming")
        answer = cli.until("流式输出", prompt=True)
        assert answer.count("流式") == 1 and server.requests[-1]["content"] == "中文问题", answer
        cli.exit()
    assert "original-buffer-marker" in screen() and "流式输出" not in screen()


def exercise(mint, root, server):
    env = responses_env(root, server, MINT_HOME=str(root / "state"), TERM="xterm-256color", MINT_MODELS_DEV="off")
    server.requests, server.steps = [], []
    with launch([mint, "--tui", "--no-history"], root, dict(env, TERM="dumb")) as cli:
        cli.until("Full screen unavailable", prompt=True)
        cli.exit()
    controls(mint, root, server, env)
    fullscreen(mint, root, server, env)
    assert len(server.requests) == 9 and not server.steps


if __name__ == "__main__":
    hidden_runner("cli.windows_tui_test", lambda: run_scripted(exercise, Endpoint))
