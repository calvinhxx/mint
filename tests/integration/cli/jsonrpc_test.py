"""Check correlated terminal responses and mixed JSONL and RPC traffic.
核对终态响应与请求的关联，以及 JSONL 和 RPC 混合使用时的行为。
"""

import json
import subprocess
import threading

from cli.serve_cli_test import DelayedReply
from support.cli import responses_env, run_cli
from support.loopback import Endpoint, run_scripted
from support.responses import answer, call, completed


def rpc(identifier, method, **params):
    return {"jsonrpc": "2.0", "id": identifier, "method": method, "params": params}


def lines(*requests):
    return "".join(json.dumps(request) + "\n" for request in requests)


def test_replies(mint, root, server, delayed):
    env = responses_env(root, server, MINT_MODELS_DEV="off")
    requests = [
        rpc(7, "ask", prompt="create the file"),
        rpc("bad", "ask", prompt="provider failure"),
        rpc("prepare", "ask", prompt="read @missing.txt"),
        rpc(0, "ask", prompt=" "),
        rpc(-12, "ask", prompt=123),
        rpc(99, "no_such_method"),
        {"method": "ask", "id": "flat", "prompt": "plain"},
        rpc("end", "shutdown"),
    ]
    replies = [
        completed(call("create", "create_file", path="result.txt", content="ok")),
        answer("created"),
        (503, {"error": {"message": "unavailable"}}),
        answer("plain response"),
    ]
    run = run_cli(mint, root, server, "--serve", "--session", "work", "--edit",
                  "--permission-mode", "auto-edit", env=env, stdin=lines(*requests), replies=replies)
    assert run.returncode == 0 and not run.stderr, run
    records = list(map(json.loads, run.stdout.splitlines()))
    envelopes = [r for r in records if r.get("jsonrpc") == "2.0"]
    by_id = {r["id"]: r for r in envelopes}
    assert len(envelopes) == len(by_id) == 7 and set(by_id) == {7, "bad", "prepare", 0, -12, 99, "end"}
    assert all(isinstance(r["id"], int) for r in envelopes if r["id"] in (7, 0, -12, 99))
    flat, = [r for r in records if r.get("type") in ("result", "error")]
    assert flat["request_id"] == "flat" and flat["answer"] == "plain response", flat
    ok = by_id[7]["result"]
    assert ok["request_id"] == "7" and ok["answer"] == "created" and ok["answered"], ok
    assert ok["saved_revision"] > 0 and ok["checkpoint_id"] == 1 and ok["session"] == "work", ok
    assert (root / "result.txt").read_bytes() == b"ok"
    failed = by_id["bad"]["result"]
    assert failed["status"] == "failed" and "503" in failed["error"] and not failed["answered"], failed
    assert "Question not sent" in by_id["prepare"]["error"]["message"]
    assert by_id[-12]["error"]["code"] == -32602 and "prompt" in by_id[0]["error"]["message"]
    assert by_id[99]["error"]["code"] == -32601
    for name in (7, "bad"):
        req_id = str(name)
        events = [r for r in records if r.get("request_id") == req_id]
        assert events[0]["type"] == "turn_started" and events[-1]["type"] == "turn_finished"
        assert records.index(events[-1]) < records.index(by_id[name])
        assert events[-1]["budget"] == by_id[name]["result"]["budget"]

    # Cancel only after the flat stream has begun. Drain through shutdown to detect extra replies.
    # 等扁平的流式事件开始后才取消，读取直至关闭以检测多余回包。
    delayed.inputs = []
    delayed.release = threading.Event()
    env = responses_env(root, delayed, MINT_MODELS_DEV="off")
    with subprocess.Popen([mint, "--serve"], cwd=root, env=env, encoding="utf-8",
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as client:
        records = []

        def consume():
            for line in client.stdout:
                event = json.loads(line)
                records.append(event)
                if event.get("type") == "text_delta":
                    client.stdin.write(lines(rpc("stop", "cancel", target_id="active"), rpc("bye", "shutdown")))
                    client.stdin.flush()

        reader = threading.Thread(target=consume)
        reader.start()
        try:
            client.stdin.write(lines(rpc("active", "ask", prompt="wait", stream=True)))
            client.stdin.flush()
            assert client.wait(timeout=10) == 0 and not client.stderr.read()
        finally:
            delayed.release.set()
            if client.poll() is None:
                client.kill()
                client.wait(timeout=4)
            reader.join(timeout=4)
    assert not reader.is_alive()
    assert not any(r.get("type") in ("result", "error") for r in records), records
    assert sorted(r["id"] for r in records if r.get("jsonrpc") == "2.0") == ["active", "bye", "stop"]
    result, = [r["result"] for r in records if r.get("id") == "active"]
    assert result["status"] == "cancelled" and not result["answered"] and result["error"], result


if __name__ == "__main__":
    run_scripted(test_replies, Endpoint, DelayedReply)
