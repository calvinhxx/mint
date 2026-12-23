"""Verify parallel delegation to two different protocols on loopback servers.
通过本地回环服务验证向两个不同协议的子代理并行委派任务。
"""

from http.server import ThreadingHTTPServer
import subprocess
import threading

from support.cli import isolated_env
from support.loopback import HeaderEndpoint, run_scripted, serving
from support.messages import mixed_reply
from support.responses import KEY, MESSAGE, REASONING, answer, call, check_replay, completed


class Worker(HeaderEndpoint):
    def send_response(self, code, message=None):
        # All requests in the parallel group must arrive before any response starts.
        # 并发组内所有请求必须全部到达后才允许开始响应，不靠耗时阈值判断并发。
        limit = getattr(self.server, "barrier_limit", 1)
        if self.server.barrier and len(self.server.calls) <= limit:
            try:
                self.server.barrier.wait(timeout=5)
                if self.server.wait_for and not self.server.wait_for.wait(timeout=5):
                    code = 503
            except threading.BrokenBarrierError:
                code = 503
        super().send_response(code, message)

    def do_POST(self):
        sent = self.server.sent
        try:
            super().do_POST()
        finally:
            sent.set()


def test_parallel(mint, root, parent, first, second):
    servers = (parent, first, second)
    main, one, two = [f"http://127.0.0.1:{server.server_port}" for server in servers]
    env = isolated_env(root, OPENAI_BASE_URL=main + "/v1", OPENAI_MODEL="parent", OPENAI_API_KEY=KEY,
                       MINT_PRICE_PER_MTOK="2,0.25,4", MINT_SUBAGENT_BASE_URL=one + "/worker",
                       MINT_SUBAGENT_MODEL="first-model", MINT_SUBAGENT_API_KEY="mock-first-key",
                       MINT_SUBAGENT_PRICE_PER_MTOK="1,0.1,3", ANTHROPIC_BASE_URL=two,
                       ANTHROPIC_MODEL="claude-test", ANTHROPIC_API_KEY="mock-second-key",
                       MINT_SUBAGENT2_PRICE_PER_MTOK="3,0.25,6,3.75", MINT_MAX_OUTPUT_TOKENS="512")
    flags = ("--delegate", "--parallel-subagents", "--subagent-provider", "openai",
             "--subagent2-provider", "anthropic")
    batch = [dict(REASONING, encrypted_content="parent-only"),
             call("job-a", "delegate_task", task="inspect alpha"),
             call("job-b", "delegate_task", task="inspect beta")]
    reports = {"job-a": "private-alpha", "job-b": "private-beta"}

    def run(args=flags, *, invalid=False, unauthorized=False, serial=False, **settings):
        start = completed(*batch)
        reply = mixed_reply({"type": "text", "text": reports["job-b"]})
        scripts = ([start, completed(MESSAGE)], [answer(reports["job-a"])], [reply])
        if invalid:
            scripts = ([], [], [])
        elif unauthorized:
            scripts = ([start], scripts[1], [(401, {"error": "private-error"})])
        for server, replies in zip(servers, scripts):
            server.calls, server.headers, server.replies = [], [], list(replies)
        first.barrier = second.barrier = None if invalid or serial else threading.Barrier(2)
        first.sent, second.sent = threading.Event(), threading.Event()
        # Finish in reverse order on success. On failure, send the 401 after the sibling replies.
        # 成功时按相反顺序返回。失败时等另一个子代理应答后再发送 401。
        first.wait_for, second.wait_for = (None, first.sent) if unauthorized else (second.sent, None)
        config = {k: v for k, v in {**env, **settings}.items() if v is not None}
        keys = (KEY, env["MINT_SUBAGENT_API_KEY"], config.get("MINT_SUBAGENT2_API_KEY", env["ANTHROPIC_API_KEY"]))
        secrets = (*keys, env["ANTHROPIC_API_KEY"])
        result = subprocess.run([mint, *args, "parent-question"], env=config, cwd=root, input="",
                                capture_output=True, encoding="utf-8", timeout=15)
        assert (result.returncode != 0) == (invalid or unauthorized), result.stderr
        assert result.stdout == ("" if invalid or unauthorized else "found it\n"), result.stdout
        assert all(value not in result.stderr for value in (*secrets, "private-", "parent-only"))
        for server, replies in zip(servers, scripts):
            assert len(server.calls) == len(replies) and not server.replies, result.stderr
        if invalid:
            return
        if serial:
            assert "2 parallel subagents" not in result.stderr
        else:
            assert not first.barrier.broken, "The two child requests did not overlap"
        for server, key in zip(servers, keys):
            for (path, _, body), headers in zip(server.calls, server.headers):
                assert all(secret not in str(body) for secret in secrets)
                if server is second:
                    assert two + path == config.get("MINT_SUBAGENT2_BASE_URL", two) + "/v1/messages"
                    assert "Authorization" not in headers
                    assert headers.get_all("x-api-key") == [key] and headers["anthropic-version"] == "2023-06-01"
                    assert "input" not in body and body["messages"] == [{"role": "user", "content": "inspect beta"}]
                else:
                    assert path == ("/v1/responses" if server is parent else "/worker/responses")
                    assert headers.get_all("Authorization") == [f"Bearer {key}"]
                    assert "x-api-key" not in headers and "anthropic-version" not in headers
                    assert body["model"] == ("parent" if server is parent else "first-model")
                    if server is first:
                        assert body["input"] == [{"role": "user", "content": "inspect alpha"}]
                if server is not parent:
                    assert {t["name"] for t in body["tools"]} == {"list_files", "find_files", "read_file", "search"}
                    assert all(token not in str(body) for token in ("parent-only", "parent-question", "private-"))
        if unauthorized:
            assert "401" in result.stderr, result.stderr
            return
        before, after = [body["input"] for _, _, body in parent.calls]
        assert check_replay(before, after, batch) == reports
        for field in ("Requests 4/" + settings.get("MINT_MAX_STEPS", "8"), "Input 3600/",
                      "Cached 1400 (38.9%)", "Output 350/",
                      "first-model", second.calls[0][2]["model"]):
            assert field in result.stderr, result.stderr
        return result.stderr

    # Two parent calls at $0.001700 each, plus $0.000940 and $0.001625 for the children.
    # 主代理两次调用各花费 0.001700 美元，两个子代理分别花费 0.000940 和 0.001625 美元。
    log = run()
    assert second.calls[0][2]["model"] == "claude-test" and "Est. $0.005965/" in log, log
    # Serial fallback still uses the configured second route and charges the first child only once.
    # 即使退回串行执行，第二个任务仍使用指定路由，第一个子代理只计费一次。
    for limits in ({"MINT_MAX_STEPS": "5"}, {"MINT_MAX_PARALLEL_READS": "1"}):
        log = run(serial=True, MINT_TURN_OUTPUT_TOKENS="350", **limits)
        assert "Est. $0.005965/" in log and second.calls[0][2]["max_tokens"] == 150, log
        assert parent.calls[1][2]["max_output_tokens"] == 100
    log = run((*flags, "--subagent2-model", "override"), MINT_SUBAGENT2_MODEL="from-env",
              MINT_SUBAGENT2_PRICE_PER_MTOK="4,0.25,6,3.75", MINT_SUBAGENT2_BASE_URL=two + "/alt",
              MINT_SUBAGENT2_API_KEY="mock-override-key")
    assert second.calls[0][2]["model"] == "override" and "Est. $0.006265/" in log, log
    run(unauthorized=True)

    # Reject an unusable second route before the parent incurs any charge.
    # 第二条子代理路由不可用时，应在主代理产生任何费用前拒绝请求。
    for bad in ({"ANTHROPIC_API_KEY": None}, {"ANTHROPIC_BASE_URL": two + "?debug"},
                {"MINT_SUBAGENT2_BASE_URL": two + "/other"}, {"MINT_SUBAGENT2_PRICE_PER_MTOK": None}):
        run(invalid=True, **bad)
    for option in (("--subagent2-provider", "anthropic"), ("--subagent2-model", "worker")):
        for missing in ((), ("--delegate",), ("--parallel-subagents",)):
            run((*missing, *option), invalid=True)

    # 4-way parallel subagents cloning both configured child protocols concurrently.
    # 四路并发子代理同时克隆两个已配置的子协议实例（使用多线程服务避免单线程阻塞）。
    four_batch = [
        call("j1", "delegate_task", task="task 1"),
        call("j2", "delegate_task", task="task 2"),
        call("j3", "delegate_task", task="task 3"),
        call("j4", "delegate_task", task="task 4"),
    ]
    with (ThreadingHTTPServer(("127.0.0.1", 0), Worker) as tf,
          ThreadingHTTPServer(("127.0.0.1", 0), Worker) as ts,
          serving(tf), serving(ts)):
        parent.calls, parent.headers, parent.replies = [], [], [completed(*four_batch), completed(MESSAGE)]
        tf.calls, tf.headers, tf.replies = [], [], [answer("r-open-1"), answer("r-open-2")]
        ts.calls, ts.headers, ts.replies = [], [], [
            mixed_reply({"type": "text", "text": "r-ant-1"}),
            mixed_reply({"type": "text", "text": "r-ant-2"}),
        ]
        four_barrier = threading.Barrier(4)
        tf.barrier = ts.barrier = four_barrier
        tf.barrier_limit = ts.barrier_limit = 2
        tf.wait_for = ts.wait_for = None
        tf.sent, ts.sent = threading.Event(), threading.Event()
        four_env = {**env,
                    "MINT_SUBAGENT_BASE_URL": f"http://127.0.0.1:{tf.server_port}/worker",
                    "ANTHROPIC_BASE_URL": f"http://127.0.0.1:{ts.server_port}",
                    "MINT_MAX_SUBAGENTS": "4", "MINT_MAX_STEPS": "14",
                    "MINT_MAX_CALLS": "16", "MINT_MAX_PARALLEL_READS": "4"}
        four_res = subprocess.run([mint, *flags, "four-way-question"], env=four_env, cwd=root, input="",
                                  capture_output=True, encoding="utf-8", timeout=15)
        assert four_res.returncode == 0 and four_res.stdout == "found it\n", four_res.stderr
        assert "4 parallel subagents" in four_res.stderr, four_res.stderr
        assert not four_barrier.broken, "The four child requests did not overlap concurrently"
        assert len(tf.calls) == 2 and len(ts.calls) == 2
        four_out = check_replay(parent.calls[0][2]["input"], parent.calls[1][2]["input"], four_batch)
        assert {four_out["j1"], four_out["j3"]} == {"r-open-1", "r-open-2"}, four_out
        assert {four_out["j2"], four_out["j4"]} == {"r-ant-1", "r-ant-2"}, four_out

    offline = {k: v for k, v in env.items() if k in ("HOME", "SystemRoot")}
    result = subprocess.run([mint, *flags, "--models"], cwd=root, env=offline, input="",
                            capture_output=True, encoding="utf-8", timeout=10)
    assert result.returncode == 0 and not result.stderr
    assert "Subagent 1  gpt-5.4-mini (Responses)" in result.stdout
    assert "Subagent 2  claude-sonnet-5-5 (Messages)" in result.stdout


if __name__ == "__main__":
    run_scripted(test_parallel, HeaderEndpoint, Worker, Worker)
