"""Verify ordered requests, live status and cancellation against a blocked provider.
使用阻塞的模拟服务验证请求顺序、实时状态与取消。
"""

from http.server import BaseHTTPRequestHandler
import json
import os
import queue
import subprocess
import threading
import time

from support.cli import responses_env
from support.loopback import ThreadingHTTPServer, run_scripted, serving
from support.responses import answer_body, call, completed


class DelayedReply(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.inputs.append(body["input"])
        self.send_response(200)
        if len(self.server.inputs) == 1:
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            delta = {"type": "response.output_text.delta", "delta": "partial", "output_index": 0, "content_index": 0}
            self.wfile.write(f"data: {json.dumps(delta)}\n\n".encode())
            # No final reply until Mint has acknowledged cancellation and closed this stream.
            # 在 Mint 确认取消并关闭流之前不返回最终回复。
            self.server.release.wait(timeout=15)
            return
        encoded = json.dumps(answer_body("done")).encode()
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)


def test_controls(mint, root, server):
    server.inputs = []
    server.release = threading.Event()
    received = queue.Queue()
    events = []
    env = responses_env(root, server)
    for flags in (["--serve", "--stream"], ["--serve", "--provider", "unknown"]):
        failed = subprocess.run([mint, *flags], cwd=root, env=env, capture_output=True,
                                input=b"", timeout=5)
        assert failed.returncode != 0 and not failed.stderr
        assert json.loads(failed.stdout)["type"] == "error"
    ordinary = subprocess.run([mint, "--bad-flag", "--", "--serve"], cwd=root, env=env,
                              capture_output=True, input=b"", timeout=5)
    assert ordinary.returncode != 0 and not ordinary.stdout and ordinary.stderr

    with subprocess.Popen([mint, "--serve"], cwd=root, env=env, encoding="utf-8",
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as client:
        def send(identifier, method, **fields):
            client.stdin.write(json.dumps({"id": identifier, "method": method, **fields}) + "\n")
            client.stdin.flush()

        def read():
            for line in client.stdout:
                received.put(line)

        def expect(identifier, kind):
            while True:
                record = json.loads(received.get(timeout=6))
                assert record["schema_version"] == 1
                events.append(record)
                if record.get("request_id") == identifier and record["type"] == kind:
                    return record

        reader = threading.Thread(target=read)
        reader.start()
        try:
            ready = expect(None, "ready")
            assert ready["supported_versions"] == [1]
            caps, policy = ready["capabilities"], ready["permissions"]
            assert caps["approval_rpc"] and "approve" in caps["methods"] and caps["max_pending"] == 16
            assert policy["edit"] == policy["shell"] == "off" and policy["mode"] == "ask"
            send("future", "initialize", versions=[99])
            assert "No common" in expect("future", "error")["error"]
            send("blocked", "ask", prompt="unnegotiated")
            assert "Initialize" in expect("blocked", "error")["error"]
            send("hello", "initialize", versions=[2, 1])
            handshake = expect("hello", "initialized")
            assert handshake["capabilities"] == caps and handshake["permissions"] == policy
            send("wrong", "ask", schema_version=2, prompt="wrong version")
            assert "schema_version" in expect("wrong", "error")["error"]
            assert not server.inputs
            send("active", "ask", prompt="interrupted", stream=True)
            assert expect("active", "text_delta")["text"] == "partial"
            send("active", "ask", prompt="duplicate")
            assert "Duplicate" in expect("active", "error")["error"]
            send("discard", "ask", prompt="discard this")
            send("next", "ask", prompt="keep this")
            for index in range(14):
                send(str(index), "status")
            send("overflow", "ask", prompt="overflow")
            assert "queue full" in expect("overflow", "error")["error"]
            send("inspect", "status", live=True)
            live = expect("inspect", "status")
            assert live["permissions"] == policy and live["capabilities"] == caps
            assert live["busy"] and live["active_request_id"] == "active" and not live["cancelling"], live
            assert live["queued"] == 16 and live["exchanges"] == 0
            send("missing", "cancel")
            assert "target_id" in expect("missing", "error")["error"]
            send("remove", "cancel", target_id="discard")
            assert "before start" in expect("discard", "error")["error"]
            assert expect("remove", "ok")["method"] == "cancel"
            send("unknown", "cancel", target_id="discard")
            assert "No active" in expect("unknown", "error")["error"]
            send("stop", "cancel", target_id="active")
            cancelled = expect("active", "result")
            assert cancelled["status"] == "cancelled" and not cancelled["answered"], cancelled
            server.release.set()
            assert expect("next", "result")["answer"] == "done"
            assert expect("13", "status")["exchanges"] == 1
            assert any(e.get("request_id") == "stop" and e.get("method") == "cancel" for e in events)
            send("bye", "shutdown")
            assert expect("bye", "ok")["method"] == "shutdown"
            # The explicit shutdown must work even when the client keeps stdin open.
            # 即使客户端没有关闭标准输入，显式 shutdown 也必须生效。
            assert client.wait(timeout=4) == 0
            assert not client.stderr.read()
        finally:
            server.release.set()
            if client.poll() is None:
                client.kill()
                client.wait(timeout=4)
            reader.join(timeout=4)
            assert not reader.is_alive()
    assert len(server.inputs) == 2 and server.inputs[1] == [{"role": "user", "content": "keep this"}], server.inputs

    invalid = [
        b'{"method":"ask","method":"status"}',
        b'{"method":"status","live":1}',
        b'{"method":"rewind","count":0}',
        b'{"method":"rewind","count":1.0}',
        b'{"method":"status","extra":' + b'[' * 20 + b'0' + b']' * 20 + b'}',
        b'{"method":"ask","attachments":["a","b","c","d","e"]}',
        b'{"method":"status"}\0trailing',
        b'{"method":"status","id":"\xff"}',
        b'x' * (256 * 1024 + 1),
    ]
    # Recover one line at a time and process a final valid request without a newline on EOF.
    # 逐行从错误恢复，并在输入结束时处理末尾无换行符的有效请求。
    last = json.dumps({"method": "status", "id": "🌱"}).encode()
    result = subprocess.run([mint, "--serve"], cwd=root, env=env, capture_output=True,
                            input=b"\n".join([*invalid, last]), timeout=5)
    assert result.returncode == 0 and not result.stderr
    records = [json.loads(line) for line in result.stdout.splitlines()]
    assert [r["type"] for r in records] == ["ready"] + ["error"] * len(invalid) + ["status"], records
    assert records[-1]["request_id"] == "🌱"

    tools = subprocess.run([mint, "--help"], cwd=root, env=env, capture_output=True, check=True, timeout=5)
    supported = []
    for flag in ("--edit", "--shell"):
        if f"mint {flag} ".encode() in tools.stdout:
            supported.append(flag)
            continue
        blocked = subprocess.run([mint, "--serve", flag, "--yes"], cwd=root, env=env,
                                 input=b"", capture_output=True, timeout=5)
        assert blocked.returncode != 0 and "unavailable" in json.loads(blocked.stdout)["error"], blocked
    if not supported:
        return
    ready = subprocess.run([mint, "--serve", *supported, "--yes"], cwd=root, env=env,
                           input=b"", capture_output=True, timeout=5, check=True)
    rights = json.loads(ready.stdout)["permissions"]
    for action in ("edit", "shell"):
        assert rights[action] == ("auto" if "--" + action in supported else "off")
    if "--edit" not in supported:
        return
    has_shell = "--shell" in supported
    for mode, edit, shell in (("auto-edit", "auto", "ask"), ("yolo", "auto", "auto"), ("rules", "rules", "rules")):
        rpc = subprocess.run([mint, "--serve", *supported, "--permission-mode", mode],
                             cwd=root, env=env, input=b'{"method":"status"}\n', check=True,
                             capture_output=True, timeout=5)
        ready, status = map(json.loads, rpc.stdout.splitlines())
        assert status["permissions"] == ready["permissions"]
        assert status["permissions"]["mode"] == mode and status["permissions"]["edit"] == edit
        assert status["permissions"]["shell"] == (shell if has_shell else "off")
        assert status["permissions"]["sandbox"] == ("off" if has_shell else "unavailable")

    # Exercise edit approvals even on builds without command execution.
    # 即便未编译命令执行功能，也要测试编辑审批。
    class ApprovalReply(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            self.server.calls.append(body)
            status, reply = self.server.replies.pop(0)
            encoded = json.dumps(reply).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(encoded)))
            self.end_headers()
            self.wfile.write(encoded)

    (root / "note.txt").write_text("alpha\n", encoding="utf-8")
    with ThreadingHTTPServer(("127.0.0.1", 0), ApprovalReply) as app_srv, serving(app_srv):
        app_env = responses_env(root, app_srv)
        # With no allow rules, reject all actions locally without sending an approval RPC.
        # 没有允许规则时在本地拒绝所有操作，不发送审批请求。
        actions = [call("edit", "edit_file", path="note.txt", old_text="alpha", new_text="blocked")]
        if has_shell:
            actions.append(call("cmd", "run_command", command="echo blocked"))
        app_srv.calls = []
        app_srv.replies = [completed(*actions), (200, answer_body("no changes"))]
        denied = subprocess.run([mint, "--serve", *supported, "--permission-mode", "rules"],
                                cwd=root, env=app_env, input=b'{"id":"a","method":"ask","prompt":"try"}\n',
                                capture_output=True, timeout=6, check=True)
        assert b"approval_request" not in denied.stdout and not denied.stderr, denied
        assert len(app_srv.calls) == 2 and not app_srv.replies
        assert str(app_srv.calls[-1]["input"]).count("No exact allow rule") == len(actions)
        assert (root / "note.txt").read_text(encoding="utf-8") == "alpha\n"
        if has_shell:
            shell = "Windows PowerShell" if os.name == "nt" else "/bin/sh"
            request = app_srv.calls[0]
            command_tool = next(t for t in request["tools"] if t["name"] == "run_command")
            assert shell in command_tool["description"], command_tool
            if os.name == "nt":
                assert "PowerShell 5.1" in request["instructions"], request["instructions"]

        def pending_action(identifier):
            if has_shell:
                return call(identifier, "run_command", command="echo wait")
            return call(identifier, "create_file", path="pending.txt", content="pending")

        app_srv.calls = []
        app_srv.replies = [
            completed(call("ed1", "edit_file", path="note.txt", old_text="alpha", new_text="beta")),
            (200, answer_body("edited-1")),
            completed(call("ed2", "edit_file", path="note.txt", old_text="beta", new_text="gamma")),
            (200, answer_body("edited-2")),
            completed(call("ed3", "create_file", path="拒绝 创建.txt", content="not allowed")),
            (200, answer_body("file-denied")),
        ]
        if has_shell:
            if os.name == "nt":
                # Keep the approval and cancellation signals independent of PowerShell module loading.
                # 让审批输出与取消信号不依赖 PowerShell 模块加载。
                approved = "[Console]::WriteLine('check 中文')"
                sleeping = "[IO.File]::WriteAllText('child-ready', ''); [Threading.Thread]::Sleep(20000)"
            else:
                approved = "echo 'check 中文'"
                sleeping = ": > child-ready; /bin/sleep 20"
            app_srv.replies.extend([
                completed(call("cmd1", "run_command", command="echo nope")),
                (200, answer_body("denied-ok")),
                completed(call("cmd2", "run_command", command=approved)),
                (200, answer_body("ran-command")),
                completed(call("cmd3", "run_command", command=sleeping)),
            ])
        app_srv.replies.append(completed(pending_action("cancel")))
        q = queue.Queue()
        with subprocess.Popen([mint, "--serve", *supported], cwd=root, env=app_env, encoding="utf-8",
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
            def send_rpc(identifier, method, **fields):
                proc.stdin.write(json.dumps({"id": identifier, "method": method, **fields}) + "\n")
                proc.stdin.flush()

            def read_rpc():
                for line in proc.stdout:
                    q.put(line)

            def wait_for(identifier, kind):
                seen = []
                while True:
                    rec = json.loads(q.get(timeout=6))
                    seen.append(rec)
                    if rec.get("request_id") == identifier and rec["type"] == kind:
                        return rec, seen

            reader = threading.Thread(target=read_rpc)
            reader.start()
            try:
                ready, _ = wait_for(None, "ready")
                assert ready["permissions"]["edit"] == "ask"
                assert ready["permissions"]["shell"] == ("ask" if has_shell else "off")
                # A file grant covers subsequent edits of note.txt only.
                # 文件授权仅覆盖后续对 note.txt 的修改。
                send_rpc("e1", "ask", prompt="edit note")
                req1, _ = wait_for("e1", "approval_request")
                assert req1["kind"] == "edit" and req1["target"] == "note.txt" and "beta" in req1["preview"], req1
                assert (root / "note.txt").read_text(encoding="utf-8") == "alpha\n"
                send_rpc("st1", "status", live=True)
                st1, _ = wait_for("st1", "status")
                assert st1["pending_approval_id"] == req1["approval_id"], st1
                send_rpc("bad1", "approve", approval_id="wrong", decision="allow_once")
                assert "No matching" in wait_for("bad1", "error")[0]["error"]
                send_rpc("bad2", "approve", approval_id=req1["approval_id"], decision="bogus")
                assert "Expected decision" in wait_for("bad2", "error")[0]["error"]
                send_rpc("ok1", "approve", approval_id=req1["approval_id"], decision="allow_file")
                assert wait_for("ok1", "ok")[0]["method"] == "approve"
                res1, _ = wait_for("e1", "result")
                assert res1["answer"] == "edited-1" and (root / "note.txt").read_text(encoding="utf-8") == "beta\n"
                send_rpc("grants", "status")
                assert wait_for("grants", "status")[0]["permissions"]["granted_files"] == 1

                send_rpc("e2", "ask", prompt="edit note again")
                res2, seen2 = wait_for("e2", "result")
                assert res2["answer"] == "edited-2" and (root / "note.txt").read_text(encoding="utf-8") == "gamma\n"
                assert not any(r["type"] == "approval_request" for r in seen2), seen2

                # Denials reach the provider without changing the filesystem.
                # 拒绝理由应送达模型，文件系统保持不变。
                send_rpc("e3", "ask", prompt="create another file")
                create, _ = wait_for("e3", "approval_request")
                assert create["kind"] == "edit" and create["target"] == "拒绝 创建.txt"
                send_rpc("reject", "approve", approval_id=create["approval_id"], decision="deny", reason="no new files")
                assert wait_for("reject", "ok")[0]["method"] == "approve"
                assert wait_for("e3", "result")[0]["answer"] == "file-denied"
                assert "no new files" in str(app_srv.calls[-1]["input"])
                assert not (root / "拒绝 创建.txt").exists()
                if has_shell:
                    send_rpc("d1", "ask", prompt="run cmd")
                    req_d, _ = wait_for("d1", "approval_request")
                    assert req_d["kind"] == "command", req_d
                    send_rpc("bad3", "approve", approval_id=req_d["approval_id"], decision="allow_file")
                    assert "allow_file" in wait_for("bad3", "error")[0]["error"]
                    send_rpc("deny1", "approve", approval_id=req_d["approval_id"], decision="deny",
                             reason="avoid side effects")
                    assert wait_for("deny1", "ok")[0]["method"] == "approve"
                    res_d, _ = wait_for("d1", "result")
                    assert res_d["answer"] == "denied-ok"
                    assert "avoid side effects" in str(app_srv.calls[-1]["input"])

                    # Check the approved shell and the actual output returned to the provider.
                    # 核对审批预览中的 Shell 和实际返回给模型的命令输出。
                    send_rpc("run", "ask", prompt="run a check")
                    req, _ = wait_for("run", "approval_request")
                    assert req["target"] == approved and shell in req["preview"], req
                    assert "unsandboxed" in req["preview"], req
                    send_rpc("allow", "approve", approval_id=req["approval_id"], decision="allow_once")
                    assert wait_for("allow", "ok")[0]["method"] == "approve"
                    assert wait_for("run", "result")[0]["answer"] == "ran-command"
                    output = next(it["output"] for it in app_srv.calls[-1]["input"]
                                  if it.get("call_id") == "cmd2" and it["type"] == "function_call_output")
                    assert "Exit code: 0" in output and "check 中文" in output, output

                    # Wait for a real child process before issuing cancellation.
                    # 等待子进程确实开始运行后再发送取消请求。
                    send_rpc("long", "ask", prompt="run a longer check")
                    req, _ = wait_for("long", "approval_request")
                    assert req["target"] == sleeping and not (root / "child-ready").exists(), req
                    send_rpc("allow-long", "approve", approval_id=req["approval_id"], decision="allow_once")
                    assert wait_for("allow-long", "ok")[0]["method"] == "approve"
                    deadline = time.monotonic() + 6
                    while not (root / "child-ready").exists():
                        assert time.monotonic() < deadline and proc.poll() is None
                        time.sleep(0.02)
                    send_rpc("stop-long", "cancel", target_id="long")
                    assert wait_for("stop-long", "ok")[0]["method"] == "cancel"
                    assert wait_for("long", "result")[0]["status"] == "cancelled"

                # Cancel while awaiting approval without granting permission.
                # 等待审批时取消，不授予权限。
                send_rpc("c1", "ask", prompt="cancel action")
                wait_for("c1", "approval_request")
                send_rpc("stop_c1", "cancel", target_id="c1")
                assert wait_for("stop_c1", "ok")[0]["method"] == "cancel"
                res_c, _ = wait_for("c1", "result")
                assert res_c["status"] == "cancelled", res_c

                send_rpc("bye2", "shutdown")
                assert wait_for("bye2", "ok")[0]["method"] == "shutdown"
                assert proc.wait(timeout=4) == 0
                assert not proc.stderr.read()
                assert not app_srv.replies and not (root / "pending.txt").exists()
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=4)
                reader.join(timeout=4)
                assert not reader.is_alive()

        # EOF releases an outstanding approval without running the action.
        # 输入结束时解除审批等待，但不执行操作。
        app_srv.calls = []
        app_srv.replies = [completed(pending_action("eof1"))]
        with subprocess.Popen([mint, "--serve", *supported], cwd=root, env=app_env, encoding="utf-8",
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
            proc.stdin.write(json.dumps({"id": "eof_ask", "method": "ask", "prompt": "wait"}) + "\n")
            proc.stdin.flush()
            for line in proc.stdout:
                if json.loads(line)["type"] == "approval_request":
                    proc.stdin.close()
                    break
            assert proc.wait(timeout=4) == 0
            assert proc.stdin.closed and not (root / "pending.txt").exists()


if __name__ == "__main__":
    run_scripted(test_controls, DelayedReply)
