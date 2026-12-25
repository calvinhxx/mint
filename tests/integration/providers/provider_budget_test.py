"""Verify mixed model prices against the requests received by one loopback server.
根据同一本地回环服务实际收到的请求，验证多模型混合计费。
"""

import json

from support.chat import chat_call, chat_reply
from support.cli import isolated_env, responses_env, run_cli
from support.loopback import run_scripted
from support.messages import reply, tool
from support.responses import CALL, KEY, MESSAGE, call, completed


def raw_size(body):
    return len(json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode())


def estimate(body):
    raw = json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode()
    ascii_bytes = sum(1 for b in raw if b < 128)
    return (ascii_bytes + 2) // 3 + (len(raw) - ascii_bytes) + 256


def test_prices(mint, root, server):
    (root / "note.txt").write_text("evidence", encoding="utf-8")
    env = responses_env(root, server, OPENAI_MODEL="parent", MINT_SUBAGENT_MODEL="child",
                        MINT_PRICE_PER_MTOK="2,0.25,4", MINT_SUBAGENT_PRICE_PER_MTOK="1,0.1,3",
                        MINT_MAX_OUTPUT_TOKENS="500")

    def run(*replies, limit=150_000_000, fail=False, **settings):
        settings["MINT_TURN_USD"] = f"{limit / 1_000_000_000:.9f}"
        result = run_cli(mint, root, server, "--delegate", "inspect", env=env, replies=replies, extra_env=settings)
        assert (result.returncode != 0) == fail, result
        assert result.stdout == ("" if fail else "found it\n"), result
        assert KEY not in result.stderr and f"Requests {len(replies)}/8" in result.stderr
        return result.stderr, [body for _, _, body in server.calls]

    start = completed(call("job", "delegate_task", task="check note"))
    read, end = completed(CALL), completed(MESSAGE)
    # A free parent at a zero balance cannot send an otherwise valid paid child request.
    # 零余额时，即使主模型免费，也不得发送配置有效的付费子代理请求。
    log, calls = run(start, fail=True, MINT_PRICE_PER_MTOK="0,0,0", MINT_RUN_USD="0")
    assert "Run cost budget exceeded" in log and calls[0]["model"] == "parent", log
    assert server.calls[0][1] is None and "Run  1 request  Est. $0.000000" in log, log
    # Each reply reports 600 uncached, 400 cached and 100 output tokens. Costs are in nanodollars.
    # 每次回复报告 600 个未缓存、400 个已缓存输入和 100 个输出 token。费用单位为纳美元。
    parent = 600 * 2000 + 400 * 250 + 100 * 4000
    child = 600 * 1000 + 400 * 100 + 100 * 3000
    log, bodies = run(start, read, end, end)
    assert [b["model"] for b in bodies] == ["parent", "child", "child", "parent"]
    for field in ("Cached 1600 (40.0%)", "Est. $0.005280/", "$0.003400", "$0.001880"):
        assert field in log, log

    # Switching back must charge earlier child requests at their own rates.
    # 切回主模型时，之前的子模型请求仍按其各自费率计费。
    cap = parent + 2 * child + estimate(bodies[-1]) * 2000 + 125 * 4000
    for delta in (0, -1):
        _, calls = run(start, read, end, end, limit=cap + delta)
        assert calls[-1]["max_output_tokens"] == 125 + delta

    # Leave one nanodollar less than the child's minimum and check that no child request is sent.
    # 将余额调至子模型最低费用还差一纳美元，确认没有发出子请求。
    expensive = {"MINT_SUBAGENT_PRICE_PER_MTOK": "10,2,20"}
    subtotal = parent + estimate(bodies[1]) * 10000
    _, calls = run(start, end, end, limit=subtotal + 125 * 20000, **expensive)
    assert calls[1]["max_output_tokens"] == 125
    log, calls = run(start, limit=subtotal + 16 * 20000 - 1, fail=True, **expensive)
    assert "cost budget" in log and calls[0]["model"] == "parent", log

    # A later parent usage report cannot release or reprice a missing child reservation.
    # 后续主模型的用量报告不能释放或重新定价子模型的未确认预留量。
    missing = (200, dict(end[1], usage=None))
    log, (_, reserved, _) = run(start, missing, end)
    held = estimate(reserved) * 1000 + reserved["max_output_tokens"] * 3000
    assert f"Confirmed est. ${2 * parent / 1_000_000_000:.6f}  Reserved ${held / 1_000_000_000:.6f}" in log, log
    assert "Output 700/8192 (200 confirmed + 500 reserved)" in log, log
    assert f"Reserved Output 500  Reserved ${held / 1_000_000_000:.6f}" in log, log
    assert "usage unconfirmed" in log and "Cached n/a" in log, log

    # A cache write replaces ordinary input cost only for those tokens.
    # 写入缓存的 token 按写入单价计费，其余普通输入仍按原价计算。
    usage = dict(end[1]["usage"], input_tokens_details={"cached_tokens": 400, "cache_write_tokens": 200})
    written = (200, dict(end[1], usage=usage))
    log, _ = run(start, written, end, MINT_SUBAGENT_PRICE_PER_MTOK="1,0.1,3,1.25")
    assert "$0.004390/" in log and "$0.000990" in log
    log, _ = run(start, end, end, MINT_SUBAGENT_PRICE_PER_MTOK="1,0.1,3,1.25")
    assert "$0.004490/" in log and "$0.001090" in log


def calibrated_cost(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    (root / "note.txt").write_text("x" * 10000, encoding="utf-8")
    # Ordinary, cached, output and write prices are 1000, 100, 3000 and 1250 nanodollars.
    # 普通输入、缓存命中、输出和写入单价分别为 1000、100、3000 和 1250 纳美元。
    cases = [
        ("anthropic", "ANTHROPIC", "max_tokens", 990000,
         reply(tool("r", "read_file", path="note.txt"), stop="tool_use"),
         reply({"type": "text", "text": "ok"}, output=16)),
        ("openai-chat", "MINT_CHAT", "max_tokens", 1090000,
         chat_reply(tool_calls=[chat_call("r", "read_file", CALL["arguments"])], finish="tool_calls"),
         chat_reply("ok", usage={"prompt_tokens": 3500, "completion_tokens": 16})),
        ("openai-compatible", "MINT_COMPAT", "max_output_tokens", 1090000,
         completed(CALL), (200, dict(completed(MESSAGE)[1], usage={"input_tokens": 3500, "output_tokens": 16}))),
    ]
    for provider, prefix, field, spent, first, end in cases:
        route = {prefix + "_MODEL": "fixture", prefix + "_BASE_URL": base, prefix + "_API_KEY": KEY}
        env = isolated_env(root, MINT_PROVIDER=provider, MINT_PRICE_PER_MTOK="1,0.1,3,1.25",
                           MINT_MAX_OUTPUT_TOKENS="128", **route)
        result = run_cli(mint, root, server, "inspect", env=env, replies=(first, end))
        assert result.returncode == 0, result
        initial, followup = (raw_size(body) for _, _, body in server.calls)
        reserved = 1000 + followup - initial + 256
        assert 3500 <= reserved < followup + 256 and f"Last input reservation {reserved} tokens" in result.stderr
        # Leave exactly the minimum output at the write rate, then one nanodollar less.
        # 按缓存写入单价预留后恰好容纳最小输出，再将总额降低一纳美元。
        bound = spent + reserved * 1250 + 16 * 3000
        for limit, replies in ((bound, (first, end)), (bound - 1, (first,))):
            result = run_cli(mint, root, server, "inspect", env=env, replies=replies,
                             extra_env={"MINT_RUN_USD": f"{limit / 1e9:.9f}"})
            if limit == bound:
                assert result.returncode == 0 and server.calls[1][2][field] == 16, result
            else:
                assert result.returncode != 0 and "Run cost budget exceeded" in result.stderr, result


if __name__ == "__main__":
    run_scripted(test_prices)
    run_scripted(calibrated_cost)
