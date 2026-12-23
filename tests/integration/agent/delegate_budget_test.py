"""Count parent and child requests under one budget with a loopback provider.
用本地回环服务核对同一预算内主代理和子代理的实际请求次数。
"""


from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import CALL, KEY, MESSAGE, call, check_replay, completed


def test_limits(mint, root, server):
    env = responses_env(root, server)
    (root / "note.txt").write_text("private-note", encoding="utf-8")

    def run(route, *replies, fail=False, **limits):
        result = run_cli(mint, root, server, "--delegate", "inspect", env=env, replies=replies, extra_env=limits)
        assert (result.returncode != 0) == fail, result
        assert result.stdout == ("" if fail else "found it\n"), result
        log = result.stderr
        assert KEY not in log and "private-note" not in log
        assert len(server.calls) == len(route), log
        bodies = [body for _, _, body in server.calls]
        assert "".join("c" if b["prompt_cache_key"] == "mint-subagent-v1" else "p"
                       for b in bodies) == route, log
        assert f"Requests {len(route)}/{limits.get('MINT_MAX_STEPS', '8')}" in log, log
        return log, bodies

    delegate = call("delegate", "delegate_task", task="inspect note")
    start, read, end = completed(delegate), completed(CALL), completed(MESSAGE)

    # Charge the whole parent batch before allocating the child's remaining tool calls.
    # 先扣除主代理整批调用，再为子代理分配剩余的工具调用额度。
    batch = [delegate, call("next", "list_files", path=".")]
    for limits in ({"MINT_MAX_STEPS": "3"}, {"MINT_MAX_CALLS": "2"}):
        _, (parent, final) = run("pp", completed(*batch), end, **limits)
        outputs = check_replay(parent["input"], final["input"], batch)
        assert outputs["delegate"].startswith("Tool error:") and "note.txt" in outputs["next"]

    for limits in ({"MINT_MAX_STEPS": "4"}, {"MINT_MAX_CALLS": "3"}):
        _, (parent, child, report, final) = run("pccp", completed(*batch), read, end, end, **limits)
        assert child.get("tool_choice") != "none"
        assert report["tool_choice"] == final["tool_choice"] == "none"
        assert "note.txt" in check_replay(parent["input"], final["input"], batch)["next"]

    # Child limits apply even when the parent has room for more work.
    # 即使主代理还有额度，子代理也受自身上限约束。
    _, calls = run("pcccp", start, read, completed(batch[1]), end, end)
    assert calls[3]["tool_choice"] == "none" and calls[4].get("tool_choice") != "none"
    six = [dict(CALL, call_id=f"read{i}") for i in range(6)]
    _, calls = run("pccp", start, completed(*six), end, end)
    assert calls[2]["tool_choice"] == "none"
    run("pc", start, completed(*six, batch[1]), fail=True)
    jobs = [call(f"job{i}", "delegate_task", task=f"inspect page {i}") for i in range(3)]
    _, calls = run("pccp", completed(*jobs), end, end, end)
    assert check_replay(calls[0]["input"], calls[-1]["input"], jobs)["job2"].startswith("Tool error:")

    # A fresh child context cannot reset parent spend. The final parent pays for both contexts.
    # 新的子代理上下文不能重置主代理开销。主代理收尾时须计入两边的消耗。
    log, calls = run("pcp", start, end, end, MINT_MAX_OUTPUT_TOKENS="200", MINT_TURN_OUTPUT_TOKENS="300")
    assert [b["max_output_tokens"] for b in calls] == [200, 200, 100]
    for field in ("Input 3000/100000", "Cached 1200 (40.0%)", "Output 300/300", "$0.002790"):
        assert field in log, log
    charged = (200, dict(start[1], usage={"input_tokens": 20000, "output_tokens": 100}))
    run("p", charged, fail=True, MINT_TURN_INPUT_TOKENS="20000")
    run("p", charged, fail=True, MINT_TURN_USD="0.01545")
    run("p", start, fail=True, MINT_TURN_OUTPUT_TOKENS="115")
    missing = (200, dict(end[1], usage=None))
    log, _ = run("pc", start, missing, fail=True, MINT_MAX_OUTPUT_TOKENS="200", MINT_TURN_OUTPUT_TOKENS="300")
    assert "usage unconfirmed" in log

    # Provider errors, excess usage and a tool call on an answer-only step must stop the entire turn.
    # 服务端错误、用量越界或在只允许回答时请求工具，均应终止整轮提问。
    over = (200, dict(end[1], usage={"input_tokens": 100, "output_tokens": 4097}))
    for error in ((401, {}), (429, {}), over):
        run("pc", start, error, fail=True)
    run("pcc", start, read, completed(batch[1]), fail=True, MINT_MAX_STEPS="4")


if __name__ == "__main__":
    run_scripted(test_limits)
