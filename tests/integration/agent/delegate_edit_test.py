"""Exercise parallel draft isolation, merge, approval and verification through real CLI processes.
通过真实命令行进程验证并行草稿隔离、合并、审批和验收。
"""

import json
import os
from pathlib import Path
from queue import Queue
import subprocess
import sys
import tempfile
import time

from agent.durable_task_test import Endpoint, Task, investigate
from support.loopback import ThreadingHTTPServer, serving
from support.responses import answer, call, completed


NOTE = "说明 文档.txt"
NEW = "a-new.txt"
BASE = "alpha\r\n用户原来的改动\r\nomega".encode()
MERGED = BASE.replace(b"alpha", b"left-value").replace(b"omega", b"right-value")
WRITES = {"edit_file", "apply_edits", "create_file"}
FLAGS = ("--edit", "--delegate-edit", "--permission-mode", "auto-edit")
FAILURES = {
    "changed": ("changed", "conflict"),
    "conflict": ("conflict",),
    "new_conflict": ("conflict",),
    "denied": ("deny", "declined", "denied"),
    "reject": ("verification",),
}


def outputs(body):
    return {item["call_id"]: item["output"] for item in body["input"]
            if item.get("type") == "function_call_output"}


def stage(task, client, variant="independent", attempt=1):
    parent, send = client.request()
    tools = {t["name"] for t in parent["tools"]}
    assert {"read_file", "delegate_task", "update_plan"} <= tools, tools
    assert not tools.intersection(WRITES | {"run_command"}), tools
    if attempt > 1:
        assert "draft-report-1" not in str(parent["input"]), parent["input"]
    run = f"run-{attempt}"
    send(completed(investigate("left", run), investigate("right", run)))

    # Hold both first responses until the requests overlap. Then let the left draft finish
    # before the right worker reads the same path, without relying on thread timing.
    # 两个首次请求都到达后才放行。先完成左侧草稿，再让右侧读取同一路径，避免依赖线程时序。
    gates = {}
    for _ in range(2):
        child, send = client.request()
        tools = {t["name"] for t in child["tools"]}
        assert WRITES | {"read_file"} <= tools, tools
        assert tools <= WRITES | {"read_file", "list_files", "find_files", "search", "read_files"}, tools
        gates[child["input"][-1]["content"]] = send
    assert set(gates) == {"private-left", "private-right"}, gates
    for name in ("left", "right"):
        gates["private-" + name](completed(call("base", "read_file", path=NOTE)))
        child, send = client.request()
        baseline = outputs(child)["base"]
        assert "alpha" in baseline and "omega" in baseline and "left-value" not in baseline, baseline
        if name == "left":
            edits = [call("replace", "edit_file", path=NOTE, old_text="alpha", new_text="left-value")]
        else:
            edits = [call("replace", "apply_edits", path=NOTE, edits=[{
                "old_text": "alpha" if variant in ("identical", "conflict") else "omega",
                "new_text": "left-value" if variant == "identical" else "right-value",
                "replace_all": False,
            }])]
        text = None
        if name == "left" or variant in ("identical", "new_conflict"):
            text = "peer" if name == "right" and variant == "new_conflict" else "draft"
            edits.extend([call("new", "create_file", path=NEW, content=text + "\n"),
                          call("created", "read_file", path=NEW)])
        send(completed(*edits, call("draft", "read_file", path=NOTE)))
        child, send = client.request()
        own = outputs(child)
        if name == "left" or variant == "identical":
            assert "left-value" in own["draft"] and "omega" in own["draft"], own
        else:
            assert "right-value" in own["draft"] and "left-value" not in own["draft"], own
        if text is not None:
            assert text in own["created"], own
        assert (task.project / NOTE).read_bytes() == BASE and not (task.project / NEW).exists()
        send(answer(f"draft-report-{attempt}-{name}"))

    parent, submit = client.request()
    reports = outputs(parent)
    for name in ("left", "right"):
        assert f"draft-report-{attempt}-{name}" in reports[f"{run}-{name}"], reports
    assert (task.project / NOTE).read_bytes() == BASE and not (task.project / NEW).exists()
    workers = task.status()["workers"]
    assert [(w["id"], w["status"], w["attempts"]) for w in workers] == [
        ("left", "staged", attempt), ("right", "staged", attempt)], workers
    return submit


def verification(fail):
    # Record the exact candidate seen by the check, independently of whether it accepts the merge.
    # 不论验收是否通过，都独立记录验收命令实际看到的候选文件字节。
    if os.name == "nt":
        command = ("if ([IO.File]::ReadAllText('a-new.txt').Trim() -ne 'draft') { exit 8 }; "
                   "[IO.File]::Copy('说明 文档.txt', 'verified.txt')")
    else:
        command = """test "$(cat a-new.txt)" = draft && cat '说明 文档.txt' > verified.txt || exit 8"""
    return command + ("; exit 9" if fail else "")


def interrupt_verification(task, tamper):
    note, created = task.project / NOTE, task.project / NEW
    note.write_bytes(BASE)
    # The signal is emitted by the actual check after every write has been published to the journal.
    # 所有写入均已记入日志后，由真实验收命令发出信号。
    if os.name == "nt":
        # Resolve both markers in the same process directory without loading filesystem cmdlets.
        # 两个标记均相对于同一个进程工作目录解析，避免加载文件系统 cmdlet。
        check = ("[IO.File]::AppendAllText('checking','x'); "
                 "for ($i=0; $i -lt 150 -and -not [IO.File]::Exists('release'); $i++) { "
                 "[Threading.Thread]::Sleep(100) }")
    else:
        check = ("printf x >> checking; i=0; while [ ! -f release ] && [ $i -lt 150 ]; "
                 "do sleep 0.1; i=$((i+1)); done")
    rules = {"allow_edits": [NOTE, NEW], "allow_commands": [check]}
    (task.home / "settings.json").write_text(json.dumps({"permissions": rules}), encoding="utf-8")
    flags = ("--edit", "--delegate-edit", "--permission-mode", "rules", "--shell", "--verify", check)
    marker, release = task.project / "checking", task.project / "release"
    with task.launch("--durable", "--session", "work", *flags, "private-parent") as client:
        submit = stage(task, client)
        submit(answer("submit"))
        try:
            deadline = time.monotonic() + 12
            while not marker.exists():
                assert client.proc.poll() is None and time.monotonic() < deadline, client.output()
                time.sleep(.03)
            assert note.read_bytes() == MERGED and created.read_bytes() == b"draft\n"
            if tamper:
                note.write_bytes(b"written by the user")
            else:
                client.crash(lambda _: None)
        finally:
            release.touch()
        if tamper:
            failed = client.finish(success=False)
            assert "rollback conflict" in failed["error"].lower() and NOTE in failed["error"], failed
            assert note.read_bytes() == b"written by the user" and not created.exists()
            return

    snapshot = task.snapshot()
    assert "journal" in snapshot and task.status()["actions"] >= 3 and task.snapshot() == snapshot
    # Resuming must reconcile file receipts and repeat the host check, without replaying worker edits.
    # 续跑必须核对文件回执并重新验收，不能自动重放子代理编辑。
    with task.launch("--resume", "work", "--continue", *flags) as resumed:
        parent, send = resumed.request()
        assert "draft-report" not in str(parent["input"])
        send(answer("Reviewed existing files"))
        final = resumed.finish()
    assert final["worker_merge"] == {"accepted": True, "files": 0, "verified": True}, final
    assert marker.read_bytes() == b"xx" and note.read_bytes() == MERGED and created.read_bytes() == b"draft\n"
    saved = task.snapshot()
    assert "journal" not in saved and "paused_task" not in saved and saved["checkpoint_id"], saved


def stop_before_merge(task, permanent):
    note, created = task.project / NOTE, task.project / NEW
    note.write_bytes(BASE)
    if os.name == "nt":
        hook = "[IO.File]::AppendAllText('hooks','h'); "
        hook += "exit 1" if permanent else "if ([IO.File]::ReadAllText('hooks') -eq 'h') { exit 1 }"
        check = verification(False) + "; [IO.File]::AppendAllText('checks','v')"
    else:
        hook = "printf h >> hooks; " + ("exit 1" if permanent else 'test "$(cat hooks)" != h')
        check = verification(False) + "; printf v >> checks"
    rules = {"allow_edits": [NOTE, NEW], "allow_commands": [check]}
    (task.home / "settings.json").write_text(json.dumps({"permissions": rules}), encoding="utf-8")
    with task.launch("--durable", "--session", "work", "--edit", "--delegate-edit",
                     "--permission-mode", "rules", "--hook", "stop=" + hook, "--shell", "--verify", check,
                     "private-parent") as client:
        stage(task, client)(answer("first draft"))
        revision, send = client.request()
        assert "stop hook" in str(revision["input"]).lower()
        # A blocked answer must not leave even a pending edit receipt or a replay guard.
        # 被拒绝的答复不能留下待提交编辑回执或防重放标识。
        assert task.status()["actions"] == 0 and "journal" not in task.snapshot()
        assert note.read_bytes() == BASE and not created.exists() and not (task.project / "checks").exists()
        send(answer("revised answer"))
        result = client.finish(success=not permanent)
    assert (task.project / "hooks").read_bytes() == b"hh"
    saved = task.snapshot()
    assert "journal" not in saved
    if permanent:
        assert not saved["exchanges"] and "checkpoint_id" not in result
        assert "Blocked by stop hook" in result["error"] and not result["worker_merge"]["accepted"]
        assert note.read_bytes() == BASE and not created.exists() and not (task.project / "checks").exists()
        assert task.status()["actions"] == 0
    else:
        assert result["answer"] == "revised answer" and result["checkpoint_id"] == 1
        assert result["worker_merge"] == {"accepted": True, "files": 2, "verified": True}
        assert (task.project / "checks").read_bytes() == b"v" and note.read_bytes() == MERGED
        assert created.read_bytes() == b"draft\n" and len(saved["exchanges"]) == 1


def exercise(task, case):
    task.env.update(MINT_MAX_STEPS="16", MINT_MAX_CALLS="32")
    if case in ("revise", "blocked"):
        return stop_before_merge(task, case == "blocked")
    if case in ("interrupted_check", "rollback_conflict"):
        return interrupt_verification(task, case == "rollback_conflict")
    note, created = task.project / NOTE, task.project / NEW
    note.write_bytes(BASE)
    flags = FLAGS
    if case in ("denied", "verify", "reject"):
        flags = ("--edit", "--delegate-edit", "--permission-mode", "rules")
        permissions = {"allow_edits": [NOTE, NEW]}
        if case == "denied":
            permissions["deny_edits"] = [NOTE]
        else:
            command = verification(case == "reject")
            permissions["allow_commands"] = [command]
            flags += ("--shell", "--verify", command)
        (task.home / "settings.json").write_text(json.dumps({"permissions": permissions}), encoding="utf-8")

    launch = ("--durable", "--session", "work", *flags, "private-parent")
    if case == "crash":
        with task.launch(*launch) as first:
            first.crash(stage(task, first))
        assert note.read_bytes() == BASE and not created.exists()
        assert "journal" not in task.snapshot()
        launch = ("--resume", "work", "--continue", *flags)

    with task.launch(*launch) as client:
        submit = stage(task, client, case, 2 if case == "crash" else 1)
        if case == "changed":
            note.write_bytes(BASE + b"\r\nuser changed this")
        submit(answer("submit"))
        final = client.finish(success=case not in FAILURES)
    if case in ("verify", "reject"):
        assert (task.project / "verified.txt").read_bytes() == MERGED
    saved = task.snapshot()
    assert "journal" not in saved, saved
    accepted = case not in FAILURES
    assert final["worker_merge"] == {"accepted": accepted, "files": 2 if accepted else 0,
                                     "verified": case == "verify"}, final
    if case in FAILURES:
        assert not created.exists() and not saved["exchanges"], saved
        assert note.read_bytes() == (BASE + b"\r\nuser changed this" if case == "changed" else BASE)
        assert any(text in final["error"].lower() for text in FAILURES[case]), final
        assert "checkpoint_id" not in final, final
    else:
        assert note.read_bytes() == (BASE.replace(b"alpha", b"left-value") if case == "identical" else MERGED)
        assert created.read_bytes() == b"draft\n" and final["checkpoint_id"] == 1, final
        assert [w["status"] for w in final["workers"]] == ["completed", "completed"], final
        assert "paused_task" not in saved and saved["exchanges"][-1]["checkpoint"] == 1, saved


if __name__ == "__main__":
    mint = Path(sys.argv[1]).resolve()
    help_text = subprocess.check_output([mint, "--help"], encoding="utf-8", timeout=5)
    cases = ["independent", "identical", "conflict", "new_conflict", "changed", "denied", "crash"]
    if "mint --shell " in help_text:
        cases += ["verify", "reject", "interrupted_check", "rollback_conflict", "revise", "blocked"]
    with ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server, serving(server):
        for case in cases:
            server.requests = Queue()
            with tempfile.TemporaryDirectory() as folder:
                task = Task(mint, Path(folder).resolve(), server)
                # Optionally exercise a mounted checkout while session files stay on the native filesystem.
                # 可选用挂载卷测试工作区，会话文件始终位于本机文件系统。
                parent = os.environ.get("MINT_TEST_WORKSPACE_PARENT") or task.project
                with tempfile.TemporaryDirectory(dir=parent, prefix="项目 空格 ") as project:
                    task.project = Path(project).resolve()
                    exercise(task, case)
