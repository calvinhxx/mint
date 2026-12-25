"""Crash and restart named tasks against a controlled, local Responses service.
借助受控的本地 Responses 服务，强制中断并重启命名任务。
"""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
from queue import Empty, Queue
import subprocess
import sys
import tempfile
import time

from support.cli import responses_env
from support.loopback import serving
from support.responses import KEY, answer, call, completed


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        # Each request owns an independent gate, so the test can delay a specific parallel worker.
        # 每个请求都有独立的响应闸门，测试可准确暂停指定的并行子任务。
        gate = Queue()
        self.server.requests.put((body, gate.put))
        try:
            reply = gate.get(timeout=20)
        except Empty:
            return
        if reply is None:
            return
        status, payload = reply
        data = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


class Task:
    def __init__(self, mint, root, server):
        self.mint, self.server = mint, server
        self.project = root / "项目 空格"
        self.project.mkdir()
        self.home = root / "state"
        self.home.mkdir(mode=0o700)
        self.env = responses_env(root, server, MINT_HOME=str(self.home), MINT_MODELS_DEV="off",
                                 MINT_MAX_STEPS="12", MINT_MAX_OUTPUT_TOKENS="500", MINT_MAX_SUBAGENTS="3")

    @contextmanager
    def launch(self, *args):
        # Temporary files prevent diagnostic output from filling a pipe during a blocked request.
        # 等待请求放行时，用临时文件接收诊断信息，避免写满管道。
        with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err, subprocess.Popen(
                [self.mint, "--json", *args], cwd=self.project, env=self.env,
                stdin=subprocess.DEVNULL, stdout=out, stderr=err) as proc:
            try:
                yield Client(proc, out, err, self.server.requests)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait(timeout=5)

    def status(self, name="work"):
        env = {k: v for k, v in self.env.items() if k != "OPENAI_API_KEY"}
        result = subprocess.run([self.mint, "--json", "--resume", name, "--task-status"],
                                cwd=self.project, env=env, input="", encoding="utf-8", capture_output=True, timeout=5)
        assert result.returncode == 0 and not result.stderr and self.server.requests.empty(), result
        status = json.loads(result.stdout)
        assert status["type"] == "task_status" and status["session"] == name and status["revision"] > 0, status
        assert "private-" not in result.stdout and KEY not in result.stdout, result
        return status

    def snapshot(self):
        index, = (self.home / "sessions").rglob("*.json")
        return json.loads(index.read_bytes())


class Client:
    def __init__(self, proc, out, err, requests):
        self.proc, self.out, self.err, self.requests = proc, out, err, requests

    def output(self):
        self.out.seek(0)
        self.err.seek(0)
        return self.out.read().decode(), self.err.read().decode()

    def request(self):
        deadline = time.monotonic() + 10
        while self.proc.poll() is None and time.monotonic() < deadline:
            try:
                return self.requests.get(timeout=.1)
            except Empty:
                pass
        raise AssertionError(("Missing model request", self.proc.returncode, self.output()))

    def crash(self, release):
        self.proc.kill()
        assert self.proc.wait(timeout=5) != 0
        release(None)

    def finish(self, success=True):
        code = self.proc.wait(timeout=10)
        stdout, stderr = self.output()
        assert (code == 0) == success and self.requests.empty(), (stdout, stderr)
        events = [json.loads(line) for line in stdout.splitlines()]
        final = events[-1]
        assert final["type"] == "result" and (final["status"] == "completed") == success, final
        return final


def investigate(job, run, *dependencies):
    return call(run + "-" + job, "delegate_task", id=job, task="private-" + job,
                depends_on=list(dependencies))


def batch(run):
    return completed(investigate("left", run), investigate("right", run), investigate("merge", run, "left", "right"))


def children(task):
    flags = ("--delegate", "--parallel-subagents")
    with task.launch("--durable", "--session", "work", *flags, "private-parent") as first:
        start, send = first.request()
        spec, = [t for t in start["tools"] if t["name"] == "delegate_task"]
        assert {"id", "task", "depends_on"} <= set(spec["parameters"]["properties"])
        send(batch("one"))
        # Hold both child replies until both requests arrive. No sleeps define the crash point.
        # 等两个子任务都发出请求后再返回结果，崩溃时机不依赖固定休眠。
        gates = {}
        for _ in range(2):
            body, send = first.request()
            assert body["prompt_cache_key"] == "mint-subagent-v1"
            gates[body["input"][-1]["content"]] = send
        gates["private-left"](answer("private-evidence-left"))
        deadline = time.monotonic() + 8
        while True:
            status = task.status()
            states = {w["id"]: w["status"] for w in status["workers"]}
            if states == {"left": "completed", "right": "running", "merge": "pending"}:
                break
            assert time.monotonic() < deadline, status
            time.sleep(.03)
        first.crash(gates["private-right"])

    status = task.status()
    assert status["task_paused"] and status["durable"]
    assert [w["attempts"] for w in status["workers"]] == [1, 1, 0]
    assert all(not {"task", "report"}.intersection(w) for w in status["workers"])
    saved = task.snapshot()
    assert not saved["exchanges"] and saved["revision"] == status["revision"]
    left, right, merge = saved["paused_task"]["workers"]
    assert left["report"] == "private-evidence-left" and left["requests"] == 1
    assert right["status"] == "running" and not right["report"]
    assert merge["status"] == "pending" and merge["depends_on"] == ["left", "right"]
    assert KEY not in str(saved) and "one-left" not in str(saved)

    # Termination must release the lease. Only the unfinished worker and merge run after restart.
    # 强杀后必须释放运行锁，重启后只有未完成的任务和合并任务需要执行。
    with task.launch("--resume", "work", "--continue", *flags) as resumed:
        parent, send = resumed.request()
        assert "private-evidence-left" in str(parent["input"]) and "right" in str(parent["input"])
        send(batch("two"))
        retry, send = resumed.request()
        assert retry["prompt_cache_key"] == "mint-subagent-v1" and "private-right" in str(retry["input"])
        send(answer("private-evidence-right"))
        merged, send = resumed.request()
        assert merged["prompt_cache_key"] == "mint-subagent-v1"
        assert all(token in str(merged["input"]) for token in
                   ("private-merge", "private-evidence-left", "private-evidence-right", "untrusted"))
        assert "private-parent" not in str(merged)
        send(answer("private-evidence-merge"))
        parent, send = resumed.request()
        results = [item for item in parent["input"] if item.get("type") == "function_call_output"]
        assert [item["call_id"] for item in results] == ["two-left", "two-right", "two-merge"], results
        for item, name in zip(results, ("left", "right", "merge")):
            assert "private-evidence-" + name in item["output"], results
        workers = task.status()["workers"]
        assert [w["attempts"] for w in workers] == [1, 2, 1] and all(w["status"] == "completed" for w in workers)
        assert workers[-1]["depends_on"] == ["left", "right"]
        send(answer("done"))
        final = resumed.finish()
        assert final["durable"] and final["workers"] == workers and final["budget"]["requests"] == 4, final
    done = task.status()
    assert not done["task_paused"] and not done["workers"] and done["revision"] == final["saved_revision"]
    saved = task.snapshot()
    assert len(saved["exchanges"]) == 1 and "paused_task" not in saved and "private-evidence-" not in str(saved)


def service_failure(task):
    with task.launch("--durable", "--delegate", "investigate") as first:
        _, send = first.request()
        send(completed(investigate("left", "one"), investigate("right", "one")))
        left, send = first.request()
        assert "private-left" in str(left["input"])
        send(answer("private-evidence-left"))
        right, send = first.request()
        assert "private-right" in str(right["input"])
        send((503, {"error": {"message": "private-provider-error"}}))
        failure = first.finish(success=False)
    assert failure["task_paused"] and failure["session"] and failure["saved_revision"] > 0, failure
    saved = task.snapshot()
    assert "private-provider-error" not in str(saved) and not saved["exchanges"]
    status = task.status(failure["session"])
    assert [worker["status"] for worker in status["workers"]] == ["completed", "failed"]
    assert failure["workers"] == status["workers"]

    # A restart without --delegate must withhold both the child reports and their original prompts.
    # 重启时未开启 --delegate 则不能发送子任务报告或子任务原始提问。
    with task.launch("--resume", failure["session"], "--continue") as resumed:
        parent, send = resumed.request()
        assert "private-" not in str(parent)
        assert "delegate_task" not in {t["name"] for t in parent["tools"]}
        send(answer("finished locally"))
        resumed.finish()
    assert "paused_task" not in task.snapshot()


def edits(task):
    note = task.project / "说明.txt"
    note.write_bytes(b"before\r\n")
    flags = ("--edit", "--permission-mode", "rules")
    (task.home / "settings.json").write_text(json.dumps({"permissions": {"allow_edits": [note.name]}}))
    edit = call("first", "edit_file", path=note.name, old_text="before", new_text="after")
    with task.launch("--durable", "--session", "work", *flags, "private-edit") as first:
        _, send = first.request()
        send(completed(edit))
        _, pending = first.request()
        assert note.read_bytes() == b"after\r\n"
        first.crash(pending)
    saved = task.snapshot()
    assert "journal" in saved and len(saved["paused_task"]["actions"]) == 1, saved
    assert "after" not in str(saved)
    # Inspection is offline and must leave the edit journal for the next actual recovery.
    # 离线检查不得提前消费编辑日志，恢复操作应由后续续跑执行。
    assert task.status()["actions"] == 1 and task.snapshot() == saved
    # Restore the match by hand. Replaying the old edit would now overwrite the user's change.
    # 手动恢复旧匹配文本，此时重放原编辑将覆盖用户的修改。
    note.write_bytes(b"before\r\nuser changed\r\n")
    with task.launch("--resume", "work", "--continue", *flags) as resumed:
        _, send = resumed.request()
        send(completed(call("replay", "edit_file", path=note.name, old_text="before",
                            new_text="after", replace_all=False)))
        followup, send = resumed.request()
        assert "already attempted" in followup["input"][-1]["output"], followup["input"]
        send(answer("reviewed"))
        resumed.finish()
    saved = task.snapshot()
    assert "paused_task" not in saved and "journal" not in saved and saved["checkpoint_id"]
    assert not list((task.home / "sessions").rglob("*.edit"))
    assert note.read_bytes() == b"before\r\nuser changed\r\n"


def command_and_check(task):
    help_text = subprocess.check_output([task.mint, "--help"], cwd=task.project, env=task.env,
                                        encoding="utf-8", timeout=5)
    if "mint --shell " not in help_text:
        return
    command = "[IO.File]::AppendAllText('writes','x')" if os.name == "nt" else "printf x >> writes"
    check = "[IO.File]::AppendAllText('checks','y')" if os.name == "nt" else "printf y >> checks"
    flags = ("--shell", "--permission-mode", "rules")
    (task.home / "settings.json").write_text(json.dumps({"permissions": {"allow_commands": [command, check]}}))
    with task.launch("--session", "work", "--durable", *flags, "--verify", check, "check once") as first:
        _, send = first.request()
        send(completed(call("one", "run_command", command=command, timeout_seconds=None)))
        _, pending = first.request()
        assert (task.project / "writes").read_bytes() == b"x"
        first.crash(pending)
    index = task.snapshot()
    assert command not in str(index) and check not in str(index)
    with task.launch("--resume", "work", "--continue", *flags, "--verify", "echo changed") as wrong:
        assert "original verification" in wrong.finish(success=False)["error"]
    assert task.snapshot() == index and not (task.project / "checks").exists()

    # The approved verification is a fresh host check. The old model command must remain blocked.
    # 宿主验收需重新执行，模型提出的旧命令仍须阻止。
    with task.launch("--resume", "work", "--continue", *flags, "--verify", check) as resumed:
        _, send = resumed.request()
        send(completed(call("new", "run_command", command=command, timeout_seconds=30)))
        request, send = resumed.request()
        assert "already attempted" in request["input"][-1]["output"]
        send(answer("done"))
        resumed.finish()
    assert (task.project / "writes").read_bytes() == b"x" and (task.project / "checks").read_bytes() == b"y"


def competing_writers(task):
    # A normal session still publishes a single revision for a completed question.
    # 普通会话完成一次问答仍然只发布一个版本。
    with task.launch("--session", "work", "ordinary") as normal:
        _, send = normal.request()
        assert not list((task.home / "sessions").rglob("*.json"))
        send(answer("seed"))
        assert normal.finish()["saved_revision"] == 1

    # While the first model request is pending, another client may inspect but cannot take over.
    # 原进程等待模型时，另一客户端可以查看状态，但不能接管任务。
    with task.launch("--resume", "work", "--durable", "private-race") as owner:
        _, release = owner.request()
        status = task.status()
        assert status["task_paused"] and status["durable"] and status["revision"] > 1
        saved = task.snapshot()
        with task.launch("--resume", "work", "--continue") as contender:
            assert contender.proc.wait(timeout=5) != 0
            stdout, stderr = contender.output()
            denied = json.loads(stdout.splitlines()[-1])
            assert "active" in denied["error"].lower() and task.server.requests.empty(), (denied, stderr)
        assert task.snapshot() == saved
        release(answer("owner finished"))
        owner.finish()
    saved = task.snapshot()
    assert saved["exchanges"][-1]["answer"] == "owner finished" and "paused_task" not in saved


def stale_revision(task):
    note = task.project / "note.txt"
    note.write_bytes(b"user text\r\n")
    with task.launch("--session", "work", "--durable", "--edit", "--permission-mode", "auto-edit",
                     "private-race") as stale:
        _, release = stale.request()
        # Simulate an older writer that replaces the index atomically without taking the task lease.
        # 模拟旧版客户端未获取任务运行锁就原子替换会话索引。
        index, = (task.home / "sessions").rglob("*.json")
        saved = json.loads(index.read_bytes())
        saved["revision"] += 1
        published = json.dumps(saved).encode()
        with tempfile.NamedTemporaryFile(dir=index.parent, delete=False) as file:
            file.write(published)
        Path(file.name).replace(index)
        release(completed(call("stale", "edit_file", path=note.name, old_text="user text", new_text="unexpected")))
        failed = stale.finish(success=False)
        assert failed["save_failed"] and failed["requires_resume"] and "changed" in failed["error"].lower(), failed
        assert note.read_bytes() == b"user text\r\n" and index.read_bytes() == published


if __name__ == "__main__":
    mint = Path(sys.argv[1]).resolve()
    for exercise in (children, service_failure, edits, command_and_check, competing_writers, stale_revision):
        with tempfile.TemporaryDirectory() as folder, ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server:
            server.requests = Queue()
            with serving(server):
                exercise(Task(mint, Path(folder).resolve(), server))
