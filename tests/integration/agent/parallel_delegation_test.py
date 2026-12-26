"""Check concurrent child requests, ordered reports and cancellation on loopback.
用本地回环服务验证子代理并发请求、按序返回报告及失败取消。
"""

from http.server import BaseHTTPRequestHandler
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading

from support.cli import responses_env
from support.loopback import ThreadingHTTPServer, serving
from support.responses import KEY, MESSAGE, REASONING, answer, call, check_replay, completed

TASKS = ("private-left", "private-right")
JOBS = [call(task, "delegate_task", task=task) for task in TASKS]


def read_items(task):
    # Reuse the same IDs to catch accidental sharing of replay or tool state.
    # 复用相同标识，检测回放数据或工具状态是否意外共享。
    return [dict(REASONING, encrypted_content=f"{task}-replay"),
            call("read", "read_file", path=f"{task}.txt")]


class Endpoint(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        server = self.server
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        task = body["input"][0]["content"]
        initial = len(body["input"]) == 1
        with server.lock:
            server.calls.append((task, self.path, self.headers.get("Authorization"), body))

        if task == "parent":
            status, reply = completed(*JOBS) if initial else completed(MESSAGE)
        elif task in TASKS:
            # Neither child gets its first reply until both requests have arrived.
            # 两个子代理的首次请求都到达后，才允许返回首个响应。
            if initial and server.parallel:
                try:
                    server.arrived.wait()
                except threading.BrokenBarrierError:
                    self.send_error(500)
                    return
            if server.fail:
                if task == TASKS[1]:
                    # A client waiting for this reply would deadlock until the subprocess timeout.
                    # 客户端若未取消该请求，将一直阻塞到子进程超时。
                    server.exited.wait(timeout=15)
                    return
                status, reply = 429, {"error": {"message": "private-provider-error"}}
            elif initial:
                status, reply = completed(*read_items(task))
            else:
                if server.parallel and task == TASKS[0] and not server.right_done.wait(timeout=5):
                    self.send_error(500)
                    return
                status, reply = answer(f"{task}-report")
            if task == TASKS[1]:
                reply["usage"] = {"input_tokens": 2000, "input_tokens_details": {"cached_tokens": 800},
                                  "output_tokens": 200, "total_tokens": 2200}
        else:
            self.send_error(400)
            return

        data = json.dumps(reply).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)
        self.wfile.flush()
        if task == TASKS[1] and not initial:
            server.right_done.set()


def run(mint, root, *args, fail=False, **settings):
    with ThreadingHTTPServer(("127.0.0.1", 0), Endpoint) as server:
        server.calls, server.lock = [], threading.Lock()
        server.parallel, server.fail = "--parallel-subagents" in args, fail
        server.arrived = threading.Barrier(2, timeout=5)
        server.right_done, server.exited = threading.Event(), threading.Event()
        env = responses_env(root, server, MINT_MAX_OUTPUT_TOKENS="500", **settings)
        with serving(server):
            try:
                result = subprocess.run([mint, *args, "parent"], cwd=root, env=env, input="",
                                        capture_output=True, encoding="utf-8", timeout=10)
            finally:
                server.exited.set()
        assert not server.arrived.broken, "Child requests did not overlap"
        assert KEY not in result.stderr and "private-" not in result.stderr, result
        for _, path, auth, body in server.calls:
            assert path == "/v1/responses" and auth == f"Bearer {KEY}"
            assert body["model"] == "mint-test" and body["store"] is False
        return result, [(task, body) for task, _, _, body in server.calls]


def test_parallel(mint, root):
    for task in TASKS:
        (root / f"{task}.txt").write_text(f"{task}-evidence", encoding="utf-8")
    parallel = ("--delegate", "--parallel-subagents")
    invalid, calls = run(mint, root, "--parallel-subagents")
    assert invalid.returncode != 0 and "--delegate" in invalid.stderr and not calls, invalid

    for args in (("--delegate",), parallel):
        result, calls = run(mint, root, *args)
        assert result.returncode == 0 and result.stdout == "found it\n", result
        route = [task for task, _ in calls]
        assert len(calls) == 6 and route[0] == route[-1] == "parent", route
        if args == parallel:
            assert set(route[1:3]) == set(route[3:5]) == set(TASKS), route
        else:
            assert route[1:5] == [task for task in TASKS for _ in range(2)], route
        for task in TASKS:
            first, last = [body for name, body in calls if name == task]
            for body in (first, last):
                assert body["prompt_cache_key"] == "mint-subagent-v1" and not body.get("stream")
                assert {t["name"] for t in body["tools"]} == {"list_files", "find_files", "read_file", "search"}
            assert first["input"] == [{"role": "user", "content": task}]
            assert check_replay(first["input"], last["input"], read_items(task)) == {
                "read": f"1: {task}-evidence\n"}
        # The right report arrives first in parallel, but the parent must replay in call order.
        # 并行时右侧报告先返回，主代理仍须按调用顺序回放。
        assert check_replay(calls[0][1]["input"], calls[-1][1]["input"], JOBS) == {
            task: f"{task}-report" for task in TASKS}
        for field in ("Requests 6/8", "Input 8000/100000", "Cached 3200 (40.0%)", "Output 800/8192",
                      "$0.007440", "Main mint-test  Requests 2  Input 2000"):
            assert field in result.stderr, result.stderr
        if args == parallel:
            assert "2 parallel subagents" in result.stderr
            assert "Subagent 1 mint-test  Requests 2  Input 2000" in result.stderr
            assert "Subagent 2 mint-test  Requests 2  Input 4000" in result.stderr
        else:
            assert "Subagent mint-test  Requests 4  Input 6000" in result.stderr

    # The parent used 100 of 903 tokens. Each child has a fixed share until both finish.
    # 主代理已用掉 903 个 token 中的 100 个。两个子代理在并发执行期间各自使用固定份额。
    limited, calls = run(mint, root, *parallel, MINT_TURN_OUTPUT_TOKENS="903")
    assert limited.returncode == 0 and "Output 800/903" in limited.stderr, limited
    for task, caps in zip(("parent", *TASKS), ([500, 203], [402, 302], [401, 201])):
        assert [body["max_output_tokens"] for name, body in calls if name == task] == caps

    # One child can afford its first request, the other cannot. Neither should be charged.
    # 仅一方能够负担首个请求时，两个子代理均不能产生费用。
    for limits in ({"MINT_TURN_OUTPUT_TOKENS": "131"},
                   {"MINT_SUBAGENT2_PRICE_PER_MTOK": "1000,0,1"},
                   {"MINT_SUBAGENT_PRICE_PER_MTOK": "1000,0,1", "MINT_SUBAGENT2_PRICE_PER_MTOK": "1,0,1"}):
        denied, calls = run(mint, root, *parallel, **limits)
        assert denied.returncode != 0 and "budget" in denied.stderr, denied.stderr
        assert len(calls) == 1 and calls[0][0] == "parent" and "Requests 1/8" in denied.stderr
        assert "usage unconfirmed" not in denied.stderr

    # The run cap must also constrain both halves of the parallel admission check.
    # 跨轮上限也必须约束并发准入时的两份预算。
    denied, calls = run(mint, root, *parallel, MINT_RUN_USD="0.020",
                        MINT_SUBAGENT2_PRICE_PER_MTOK="10,0,1")
    assert denied.returncode != 0 and "Run cost budget exceeded" in denied.stderr, denied
    assert len(calls) == 1 and "Remaining $0.019070" in denied.stderr, denied
    failed, calls = run(mint, root, *parallel, fail=True, MINT_RUN_USD="0.055")
    assert failed.returncode != 0 and not failed.stdout, failed
    assert len(calls) == 3 and calls[0][0] == "parent" and {t for t, _ in calls[1:]} == set(TASKS)
    for field in ("429", "usage unconfirmed", "Requests 3/8", "Run  3 requests", "Reserved"):
        assert field in failed.stderr, failed.stderr


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        test_parallel(Path(sys.argv[1]).resolve(), Path(folder))
