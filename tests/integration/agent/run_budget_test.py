"""Exercise the run-wide cost limit across real REPL turns on loopback.
在真实交互终端搭配回环服务验证跨轮费用限制。
"""

from contextlib import contextmanager

from support.cli import responses_env
from support.loopback import Endpoint, run_scripted
from support.responses import KEY, answer, call, completed
from support.terminal import read_until, send_line, terminal, terminal_process


class Gateway(Endpoint):
    def do_GET(self):
        self.server.unexpected.append((self.command, self.path))
        self.send_response(400)
        self.end_headers()

    do_HEAD = do_CONNECT = do_GET


def test_run_budget(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    env = responses_env(root, server, TERM="dumb", MINT_MODELS_DEV="off", OPENAI_MODEL="alpha",
                        MINT_PRICE_PER_MTOK="0.01,0.005,1000", MINT_MAX_OUTPUT_TOKENS="125",
                        HTTPS_PROXY=base, ALL_PROXY=base)

    @contextmanager
    def chat(limit, *options, **settings):
        server.calls, server.replies, server.unexpected = [], [], []
        with terminal() as (master, slave):
            def send(line, *replies):
                count = len(server.calls)
                server.replies.extend(replies)
                send_line(master, line)
                output = read_until(master)
                assert KEY not in output and not server.unexpected, output
                assert len(server.calls) == count + len(replies) and not server.replies, (line, output)
                return output

            with terminal_process([mint, *options], root, {**env, "MINT_RUN_USD": limit, **settings}, slave) as process:
                read_until(master)
                assert not server.calls and not server.unexpected
                yield send
                send_line(master, "/exit")
                assert process.wait(timeout=5) == 0

    def check_run(send, cost):
        for command in ("/budget", "/usage"):
            report = send(command)
            assert "Run  " in report and cost in report.split("Run  ", 1)[1], report

    # One settled reply costs $0.100008 including 400 cache hits. The next $0.101 covers
    # exactly 100 output tokens plus any nonempty input within the 100,000-token limit.
    # 首轮实际用量含 400 个缓存命中，估算为 0.100008 美元。剩余 0.101 美元在非空输入
    # 不超过 100,000 个 token 时，恰好可为 100 个输出 token 预留费用。
    with chat("0.201008") as send:
        assert "$0.201008" in send("/budget")
        assert "reply one" in send("first", answer("reply one"))
        assert server.calls[-1][2]["max_output_tokens"] == 125
        check_run(send, "$0.100008")
        assert "Saved demo." in send("/save demo")
        assert "History cleared." in send("/new")
        assert "Resumed demo" in send("/resume demo")
        assert "Model switched." in send("/model beta")
        assert "History cleared." in send("/clear")
        check_run(send, "$0.100008")
        report = send("/budget")
        assert "Input 1000  Cached 400  Output 100" in report, report
        assert "Next question limited to $0.101000" in report, report
        assert "reply two" in send("second", answer("reply two"))
        body = server.calls[-1][2]
        assert body["model"] == "beta" and body["max_output_tokens"] == 100
        check_run(send, "$0.200016")
        blocked = send("over limit")
        assert "Run cost budget exceeded" in blocked and "MINT_RUN_USD" in blocked, blocked
        check_run(send, "$0.200016")

    # Missing usage and HTTP failures must both retain the full reservation across turns.
    # 缺少用量与 HTTP 失败时都必须跨轮保留全部预留费用。
    missing = answer("no counts")
    del missing[1]["usage"]
    for reply in (missing, (503, {})):
        with chat("0.101") as send:
            assert "Reserved" in send("unconfirmed", reply)
            assert server.calls[-1][2]["max_output_tokens"] == 100
            assert "History cleared." in send("/new")
            assert "Reserved" in send("/budget")
            assert "Run cost budget exceeded" in send("blocked")

    # Two main replies and two parallel workers at their own rate are counted exactly once.
    # 两次主代理请求和两次按独立费率计费的并发子代理请求都只计入一次。
    with chat("0.401048", "--delegate", "--parallel-subagents", MINT_TURN_USD="0.35",
              MINT_SUBAGENT_MODEL="worker", MINT_SUBAGENT_PRICE_PER_MTOK="0.02,0.01,500") as send:
        jobs = [call(task, "delegate_task", task=task) for task in ("left", "right")]
        assert "combined" in send("pair", completed(*jobs), answer("ok"), answer("ok"), answer("combined"))
        assert [body["model"] for _, _, body in server.calls] == ["alpha", "worker", "worker", "alpha"]
        check_run(send, "$0.300048")
        assert "last reply" in send("after pair", answer("last reply"))
        assert server.calls[-1][2]["max_output_tokens"] == 100
        assert "Run cost budget exceeded" in send("over limit")


if __name__ == "__main__":
    run_scripted(test_run_budget, Gateway)
