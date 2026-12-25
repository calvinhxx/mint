"""Check profile limits and durable report reuse through real CLI processes.
通过实际命令行进程检查代理配置限制和跨进程报告复用。
"""

from http.server import ThreadingHTTPServer
import json
from pathlib import Path
from queue import Queue
import sys
import tempfile

from agent.durable_task_test import Endpoint, Task
from support.loopback import serving
from support.responses import answer, call, completed


def profile(task, name, instructions, steps=2, tools="read_file"):
    directory = task.project / ".mint" / "agents"
    directory.mkdir(parents=True, exist_ok=True)
    (directory / (name + ".md")).write_text(
        f"---\ntools: [{tools}]\nmax_steps: {steps}\n---\n{instructions}\n", encoding="utf-8")


def job(call_id, agent, worker=None, *dependencies):
    return call(call_id, "delegate_task", task="Inspect the project", agent=agent,
                id=worker, depends_on=list(dependencies))


def outputs(body):
    return {item["call_id"]: item["output"] for item in body["input"]
            if item.get("type") == "function_call_output"}


def selection(task):
    profile(task, "alpha", "private-alpha-guidance", 1)
    profile(task, "beta", "private-beta-guidance", 1)
    with task.launch("--agent", "alpha", "main") as client:
        parent, send = client.request()
        assert parent["tool_choice"] == "none" and "private-alpha-guidance" in parent["instructions"]
        send(answer("done"))
        assert client.finish()["budget"]["requests"] == 1

    with task.launch("--session", "work", "--durable", "--delegate", "--parallel-subagents", "compare") as client:
        _, send = client.request()
        send(completed(job("one", "alpha"), job("two", "beta")))
        gates = {}
        for _ in range(2):
            child, send = client.request()
            assert child["tool_choice"] == "none"
            name, = [n for n in ("alpha", "beta") if f"private-{n}-guidance" in child["instructions"]]
            gates[name] = send
        assert set(gates) == {"alpha", "beta"}
        gates["beta"](answer("beta-report"))
        gates["alpha"](answer("alpha-report"))
        parent, send = client.request()
        assert outputs(parent) == {"one": "alpha-report", "two": "beta-report"}
        send(completed(job("three", "beta", "worker-1"), job("four", "alpha"), job("five", "beta")))
        parent, send = client.request()
        reports = outputs(parent)
        assert "Choose a new id" in reports["three"] and "alpha-report" not in reports["three"]
        assert reports["four"].endswith("alpha-report") and reports["five"].endswith("beta-report")
        send(answer("done"))
        final = client.finish()
        assert [w["attempts"] for w in final["workers"]] == [1, 1] and final["budget"]["requests"] == 5


def restart(task, change):
    profile(task, "alpha", "private-alpha-guidance")
    with task.launch("--session", "work", "--durable", "--delegate", "inspect") as client:
        _, send = client.request()
        send(completed(job("one", "alpha", "src"), job("two", None, "review", "src")))
        _, send = client.request()
        send(answer("private-old-report"))
        downstream, send = client.request()
        assert "private-old-report" in str(downstream["input"])
        send(answer("private-derived-report"))
        _, pending = client.request()
        client.crash(pending)

    saved = task.snapshot()
    assert "private-alpha-guidance" not in str(saved)
    if change == "legacy":
        for worker in saved["paused_task"]["workers"]:
            del worker["profile_key"], worker["agent"]
        index, = (task.home / "sessions").rglob("*.json")
        index.write_text(json.dumps(saved), encoding="utf-8")
    elif change == "instructions":
        profile(task, "alpha", "private-revised-guidance")
    elif change == "tools":
        profile(task, "alpha", "private-alpha-guidance", tools="find_files")
    elif change == "steps":
        profile(task, "alpha", "private-alpha-guidance", steps=1)

    with task.launch("--resume", "work", "--continue", "--delegate") as client:
        parent, send = client.request()
        for text in ("private-old-report", "private-derived-report"):
            assert (text in str(parent["input"])) == (change == "same"), parent["input"]
        if change == "same":
            send(completed(job("cached", "alpha", "src")))
            parent, send = client.request()
            assert outputs(parent)["cached"].endswith("private-old-report")
        else:
            # An identified worker cannot switch profiles. A legacy worker must run from scratch.
            # 已绑定身份的子代理不能改用其他配置，旧版子代理必须重新执行。
            if change != "legacy":
                send(completed(job("changed", "alpha", "src")))
                parent, send = client.request()
                assert "Choose a new id" in outputs(parent)["changed"]
            send(completed(job("fresh", "alpha")))
            child, send = client.request()
            assert child["prompt_cache_key"] == "mint-subagent-v1"
            send(answer("fresh-report"))
            parent, send = client.request()
            assert outputs(parent)["fresh"] == "fresh-report"
        send(answer("done"))
        final = client.finish()
        assert final["budget"]["requests"] == {"same": 2, "legacy": 3}.get(change, 4)


if __name__ == "__main__":
    with ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server, serving(server):
        for case in ("selection", "same", "instructions", "tools", "steps", "legacy"):
            with tempfile.TemporaryDirectory() as tmp:
                server.requests = Queue()
                task = Task(Path(sys.argv[1]).resolve(), Path(tmp).resolve(), server)
                if case == "selection":
                    selection(task)
                else:
                    restart(task, case)
