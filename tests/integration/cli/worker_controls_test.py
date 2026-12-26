"""Exercise targeted cancellation while two independent agents are running.
两个独立子代理并行运行时验证定向取消。
"""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler
import json
import os
from pathlib import Path
import sys
import tempfile
import threading

from support.cli import responses_env
from support.loopback import ThreadingHTTPServer, serving
from support.responses import answer_body, call, completed

if os.name == "nt":
    from support.windows_console import hidden_runner, launch
else:
    from support.terminal import read_until, send_line, terminal, terminal_process

    @contextmanager
    def launch(args, root, env):
        with terminal() as (master, slave), terminal_process(args, root, env, slave) as process:
            class Console:
                def send(self, line):
                    send_line(master, line)

                def until(self, marker, *, prompt=False):
                    text = read_until(master, marker, timeout=8)
                    if prompt and "mint> " not in text:
                        text += read_until(master)
                    return text

                def exit(self):
                    self.send("/exit")
                    assert process.wait(timeout=5) == 0

            yield Console()


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        s = self.server
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        last = body["input"][-1]
        prompt = last.get("content", "")
        # In edit mode, reach the existing cancellation gates only after both private writes succeed.
        # 编辑模式下，两个子代理分别成功暂存修改后才进入现有的取消同步点。
        if last.get("call_id") in ("draft-first", "draft-second"):
            name = last["call_id"].removeprefix("draft-")
            s.staged[name] = last["output"]
            prompt = "private-" + name
        if prompt == "start":
            jobs = [call(name, "delegate_task", task="private-" + name,
                         **({"id": name, "depends_on": []} if s.durable else {})) for name in ("first", "second")]
            response = completed(*jobs)[1]
        elif prompt in ("private-first", "private-second") and hasattr(s, "staged") and "call_id" not in last:
            name = prompt.removeprefix("private-")
            response = completed(call("draft-" + name, "create_file", path=name + ".txt", content=name))[1]
        elif prompt == "private-first":
            s.first.set()
            if not s.release.wait(timeout=15):
                return
            response = answer_body("private-first-report")
        elif prompt == "private-second":
            # A response never arrives. Only the targeted cancellation can release the parent.
            # 此处不返回任何响应，必须定向取消才能让主代理继续。
            s.second.set()
            s.stop.wait(timeout=20)
            return
        elif last.get("type") == "function_call_output":
            s.results = [item for item in body["input"] if item.get("type") == "function_call_output"]
            response = answer_body("synthesized")
        elif prompt == "follow":
            response = answer_body("follow-up ran")
        else:
            self.send_error(400)
            return
        data = json.dumps(response)
        if body.get("stream"):
            data = "data: " + json.dumps({"type": "response.completed", "response": response}) + "\n\n"
        payload = data.encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream" if body.get("stream") else "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


def test_workers(mint, root, durable):
    with ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server, serving(server):
        server.durable = durable
        server.first, server.second = threading.Event(), threading.Event()
        server.release, server.stop = threading.Event(), threading.Event()
        server.results = []
        args = [mint, "--no-history", "--delegate", "--parallel-subagents"]
        if durable:
            args.extend(["--durable", "--session", "team"])
        env = responses_env(root, server, TERM="dumb", MINT_MAX_OUTPUT_TOKENS="500", MINT_MODELS_DEV="off")
        try:
            with launch(args, root, env) as cli:
                cli.until("Subagents  /tasks", prompt=True)
                cli.send("start")
                assert server.first.wait(6) and server.second.wait(6)
                cli.send("/tasks")
                names = ("first", "second") if durable else ("subagent-1", "subagent-2")
                view = cli.until("#2  " + names[1] + "  running")
                assert "#1  " + names[0] + "  running" in view and "private-" not in view, view
                cli.send("/queue follow")
                cli.until("Queued follow-up 1")
                cli.send("/cancel 2")
                cli.until("Cancellation requested for subagent #2")
                server.release.set()
                cli.until("follow-up ran", prompt=True)
                assert [item["call_id"] for item in server.results] == ["first", "second"], server.results
                assert server.results[0]["output"] == "private-first-report"
                assert "cancelled" in server.results[1]["output"].lower()
                cli.exit()
        finally:
            server.release.set()
            server.stop.set()


def test_cancel_drafts(mint, root):
    with ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server, serving(server):
        server.durable = False
        server.first, server.second = threading.Event(), threading.Event()
        server.release, server.stop = threading.Event(), threading.Event()
        server.staged, server.results = {}, []
        args = [mint, "--no-history", "--edit", "--delegate-edit", "--permission-mode", "auto-edit"]
        env = responses_env(root, server, TERM="dumb", MINT_MAX_STEPS="16",
                            MINT_MAX_OUTPUT_TOKENS="500", MINT_MODELS_DEV="off")
        targets = [root / "first.txt", root / "second.txt"]
        try:
            with launch(args, root, env) as cli:
                cli.until("Subagents  /tasks", prompt=True)
                cli.send("start")
                assert server.first.wait(6) and server.second.wait(6)
                assert set(server.staged) == {"first", "second"}, server.staged
                assert all("Staged privately" in text for text in server.staged.values()), server.staged
                assert not any(path.exists() for path in targets)
                cli.send("/cancel 2")
                cli.until("Cancellation requested for subagent #2")
                server.release.set()
                cli.until("No worker drafts published", prompt=True)
                assert [item["call_id"] for item in server.results] == ["first", "second"], server.results
                report = server.results[0]["output"]
                assert report.startswith("Staged privately:") and "private-first-report" in report, report
                assert "cancelled" in server.results[1]["output"].lower(), server.results
                assert not any(path.exists() for path in targets)
                cli.exit()
        finally:
            server.release.set()
            server.stop.set()


def exercise():
    mint = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        for durable in (False, True):
            test_workers(mint, Path(tmp).resolve(), durable)
        test_cancel_drafts(mint, Path(tmp).resolve())


if __name__ == "__main__":
    if os.name == "nt":
        hidden_runner("cli.worker_controls_test", exercise)
    else:
        exercise()
