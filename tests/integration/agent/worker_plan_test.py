"""Verify that explicit worker plan completions follow the accepted file transaction.
核对明确请求完成的子任务计划步骤与文件合并验收结果保持一致。
"""

from http.server import ThreadingHTTPServer
import json
from pathlib import Path
from queue import Queue
import subprocess
import sys
import tempfile

from agent.durable_task_test import Endpoint, Task, investigate
from support.loopback import serving
from support.responses import answer, call, completed


def plan(identifier, status, owner="writer", next_status="pending"):
    return call(identifier, "update_plan", steps=[
        {"step": "Edit note", "owner": owner, "status": status},
        {"step": "Review separately", "owner": None, "status": next_status},
    ], explanation=None)


def change(client, start):
    _, send = client.request()
    calls = [investigate("writer", "job")]
    if start:
        calls.insert(0, plan("start", "in_progress"))
    send(completed(*calls))
    _, send = client.request()
    send(completed(call("edit", "edit_file", path="note.txt", old_text="before", new_text="after")))
    _, send = client.request()
    send(answer("draft prepared"))
    _, send = client.request()
    return send


def exercise(task, case):
    note = task.project / "note.txt"
    note.write_bytes(b"before\n")
    flags = ["--edit", "--delegate-edit", "--permission-mode", "auto-edit"]
    if case in ("deny", "verify", "rollback"):
        flags[-1] = "rules"
        rules = {"deny_edits": ["note.txt"]}
        if case != "deny":
            command = "exit 0" if case == "verify" else "exit 7"
            flags.extend(["--shell", "--verify", command])
            rules = {"allow_edits": ["note.txt"], "allow_commands": [command]}
        (task.home / "settings.json").write_text(json.dumps({"permissions": rules}), encoding="utf-8")

    rejected = case in ("deny", "conflict", "rollback")
    with task.launch("--durable", "--session", "work", *flags, "edit the note") as client:
        send = change(client, True)
        if case != "implicit":
            # Omitting the owner preserves the existing binding. A later step may already be active.
            # 不传负责人时保留原有绑定，后续步骤也可以已经开始。
            send(completed(plan("finish", "completed", None, "in_progress" if case == "advance" else "pending")))
            parent, send = client.request()
            output = parent["input"][-1]["output"]
            assert "pending merge acceptance" in output and "Tool error" not in output, output
        if case == "withdraw":
            send(completed(plan("reopen", "pending")))
            _, send = client.request()
        elif case == "invalid":
            send(completed(plan("bad", "completed", "different")))
            parent, send = client.request()
            assert "Keep the worker id stable" in parent["input"][-1]["output"]

        paused = task.snapshot()["paused_task"]
        assert paused["workers"][0]["status"] == "staged"
        assert all(s["status"] != "completed" for s in paused["plan"]["steps"]), paused
        assert note.read_bytes() == b"before\n"
        if case == "conflict":
            note.write_bytes(b"user edit\n")
        if case == "crash":
            client.crash(send)
        else:
            send(answer("done"))
            result = client.finish(success=not rejected)
            events = [json.loads(line) for line in client.output()[0].splitlines()]
            completed_counts = [e["completed"] for e in events if e.get("type") == "plan_updated"]

    if case == "crash":
        # A new draft cannot inherit a completion request from a process that never published.
        # 新草稿不能继承未完成发布的旧进程所请求的完成状态。
        with task.launch("--resume", "work", "--continue", *flags) as resumed:
            send = change(resumed, False)
            send(answer("fresh draft"))
            result = resumed.finish()
    else:
        expected = 0 if rejected or case in ("implicit", "withdraw") else 1
        assert completed_counts[-1] == expected and not any(completed_counts[:-1]), completed_counts

    saved = task.snapshot()
    assert result["worker_merge"]["accepted"] == (not rejected), result
    if rejected:
        assert not saved["exchanges"] and "checkpoint_id" not in result
        assert note.read_bytes() == (b"user edit\n" if case == "conflict" else b"before\n")
        assert saved["paused_task"]["plan"]["steps"][0]["status"] == "in_progress"
    else:
        assert "paused_task" not in saved and result["checkpoint_id"] == 1
        assert note.read_bytes() == b"after\n" and result["workers"][0]["status"] == "completed"
        edit, review = saved["plan"]["steps"]
        expected = {"implicit": "in_progress", "withdraw": "pending", "crash": "in_progress"}
        assert edit["status"] == expected.get(case, "completed") and edit["owner"] == "writer", edit
        assert edit["ok"] == (2 if case in ("verify", "crash") else 1), edit
        assert review["status"] == ("in_progress" if case == "advance" else "pending"), review


if __name__ == "__main__":
    mint = Path(sys.argv[1]).resolve()
    cases = ["accept", "advance", "implicit", "invalid", "withdraw", "conflict", "deny", "crash"]
    if "mint --shell " in subprocess.check_output([mint, "--help"], encoding="utf-8", timeout=5):
        cases.extend(["verify", "rollback"])
    with ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server, serving(server):
        for case in cases:
            server.requests = Queue()
            with tempfile.TemporaryDirectory() as root:
                exercise(Task(mint, Path(root).resolve(), server), case)
