"""Check per-question limits against a fake provider and count actual HTTP requests.
用模拟服务验证每问的预算限制，并核对实际发出的 HTTP 请求数。
"""

import json
import os
import subprocess

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import CALL, KEY, MESSAGE, USAGE, completed


def test_budget(mint, root, server):
    (root / "note.txt").write_text("x" * 10000, encoding="utf-8")
    base = f"http://127.0.0.1:{server.server_port}/v1"

    env = responses_env(root, server, OPENAI_MODEL=None)

    def run(*replies, success=False, question="inspect", **settings):
        result = run_cli(mint, root, server, env=env, replies=replies, stdin=question, extra_env=settings)
        assert (result.returncode == 0) == success, result
        assert result.stdout == ("found it\n" if success else ""), result
        assert KEY not in result.stderr and "x" * 100 not in result.stderr
        return result.stderr, [body for _, _, body in server.calls]

    # Invalid prices or caps must fail locally without an HTTP request.
    # 非法费率或额度必须在本地被拒绝，不能发出 HTTP 请求。
    for key, invalid in [
        ("MINT_PRICE_PER_MTOK", [None, "", "1,2,3", "1,0,0", "1,0,1.0001", "1,0,2,3,4",
                                 "1,0,2,", "1,0,2,0", "1,0,2,1.0001", "0,0,1", "0,0,0,1"]),
        ("MINT_TURN_USD", ["", "-1", "0", "NaN", "1e-1", "0.1234567891"]),
        ("MINT_RUN_USD", ["", "-1", "NaN", "1e-1", "0.1234567891", "1000.000000001"]),
        ("MINT_TURN_INPUT_TOKENS", ["0", "1.0", "9" * 40]),
        ("MINT_MAX_OUTPUT_TOKENS", ["15", "30x"]),
        ("MINT_MAX_STEPS", ["0"]), ("MINT_MAX_CALLS", ["-1", "257"]), ("OPENAI_MODEL", [""])
    ]:
        for value in invalid:
            error, _ = run(**{key: value})
            assert key in error, error

    final = completed(MESSAGE)
    tool = completed(CALL)
    # The failed context request counts. Retry once only when another request fits.
    # 上下文超限的请求也计入额度。只有尚有额度时才能再重试一次。
    overflow = (400, {"error": {"code": "context_length_exceeded"}})
    error, requests = run(tool, overflow, MINT_MAX_STEPS="2")
    assert "context_length_exceeded" in error and len(requests) == 2
    _, requests = run(tool, overflow, final, MINT_MAX_STEPS="3", success=True)
    assert len(requests) == 3 and requests[-1]["tool_choice"] == "none"
    # A zero balance blocks paid requests locally, but explicit free routes keep their token limits.
    # 零余额在本地阻止付费请求，显式免费的服务仍受 token 限额约束。
    for limit in ("0", "0.000000001"):
        error, _ = run(MINT_RUN_USD=limit)
        assert "Run cost budget exceeded" in error and "Requests 0/" in error and "MINT_RUN_USD" in error, error
        if limit != "0":
            assert "Remaining $0.000000001" in error, error
    log, _ = run(final, success=True, MINT_PRICE_PER_MTOK="0,0,0", MINT_RUN_USD="0")
    assert "Run  1 request  Est. $0.000000" in log and "Remaining $0.000000" in log
    error, _ = run(MINT_TURN_USD="0.000001", MINT_RUN_USD="1000")
    assert "Turn cost budget exceeded" in error and "Remaining $1000.000000" in error
    # Zero pricing is explicit, loopback-only and still subject to token and tool caps.
    # 零费率需要显式选择，仅限回环地址，仍受 token 和工具次数限制。
    free = {"MINT_PRICE_PER_MTOK": "0,0,0", "MINT_TURN_USD": "0.000000001"}
    for key in (None, KEY):
        log, calls = run(final, success=True, OPENAI_API_KEY=key, MINT_MAX_CALLS="0", **free)
        assert "Est. $0.000000/" in log and "Input 1000/" in log
        assert calls[0]["tool_choice"] == "none" and server.calls[0][1] is None
    error, _ = run(tool, MINT_TURN_OUTPUT_TOKENS="115", **free)
    assert "output budget" in error and "Requests 1/" in error
    error, _ = run(MINT_TURN_INPUT_TOKENS="16", **free)
    assert "input budget" in error and "Requests 0/" in error
    offline = {**free, "OPENAI_BASE_URL": "https://localhost.invalid"}
    if os.name == "nt":
        offline["SystemRoot"] = os.environ["SystemRoot"]
    denied = subprocess.run([mint, "--models"], cwd=root, env=offline,
                            capture_output=True, encoding="utf-8", timeout=5)
    assert denied.returncode != 0 and "loopback" in denied.stderr
    log, _ = run(final, success=True, MINT_PRICE_PER_MTOK="1,0,2,3")
    assert "Est. $0.002000/" in log
    error, _ = run(OPENAI_BASE_URL=base + "?bad=1")
    assert "Requests 0/" in error and "unconfirmed" not in error
    error, _ = run(MINT_TURN_USD="0.000001")
    assert "cost budget" in error and "Requests 0/" in error
    error, _ = run(question="q" * 310000)
    assert "input budget" in error and "Requests 0/" in error
    error, _ = run(tool, MINT_TURN_INPUT_TOKENS="5500")
    assert "input budget" in error and "Requests 1/" in error
    error, _ = run(tool, MINT_TURN_OUTPUT_TOKENS="115")
    assert "output budget" in error and "Requests 1/" in error
    _, calls = run(tool, final, success=True, MINT_MAX_OUTPUT_TOKENS="200", MINT_TURN_OUTPUT_TOKENS="220")
    assert [r["max_output_tokens"] for r in calls] == [200, 120]
    for limits in ({"MINT_MAX_CALLS": "0"}, {"MINT_MAX_STEPS": "1"}):
        _, calls = run(final, success=True, **limits)
        assert calls[0]["tool_choice"] == "none"

    # Probe the exact cost boundary. Only the reported cache hit lowers the second reservation.
    # 验证金额边界。只有首个请求实际报告的缓存命中，才能降低第二次预留的费用。
    _, calls = run(tool, final, success=True)
    raw = json.dumps(calls[1], ensure_ascii=False, separators=(",", ":")).encode()
    asc = sum(1 for b in raw if b < 128)
    size = (asc + 2) // 3 + (len(raw) - asc) + 256
    limit = (930000 + size * 750 + 125 * 4500) / 1e9
    cap = f"{limit:.9f}"
    _, calls = run(tool, final, success=True, MINT_TURN_USD=cap)
    assert calls[1]["max_output_tokens"] == 125
    uncached = (200, dict(tool[1], usage=dict(USAGE, input_tokens_details={"cached_tokens": 0})))
    small = (200, dict(final[1], usage={"input_tokens": 1000, "output_tokens": 50}))
    summary, calls = run(uncached, small, success=True, MINT_TURN_USD=cap)
    assert calls[1]["max_output_tokens"] == 65
    assert "Cached n/a" in summary and "unconfirmed" not in summary
    summary, _ = run((200, dict(final[1], usage=uncached[1]["usage"])), success=True)
    assert "Cached 0 (0.0%)" in summary

    # Missing or malformed usage keeps the reservation, including on interrupted turns.
    # 用量缺失或无效时保留预留额度，中途中断的问答也遵循此规则。
    for usage in [None, {}, dict(USAGE, input_tokens=-1), dict(USAGE, output_tokens=1.5),
                  dict(USAGE, output_tokens=0, total_tokens=1000),
                  dict(USAGE, total_tokens=0), dict(USAGE, input_tokens_details={"cached_tokens": 1001}),
                  dict(USAGE, output_tokens_details={"reasoning_tokens": 101})]:
        error, _ = run((200, dict(tool[1], usage=usage)), MINT_TURN_OUTPUT_TOKENS="4096")
        assert "usage unconfirmed" in error and "output budget" in error and "Cached n/a" in error
    error, _ = run((200, dict(tool[1], usage={"input_tokens": 10, "output_tokens": 4097})))
    assert "Reported usage exceeded" in error and "read_file" not in error
    # Even partial counters can exceed the cap. Stop before the tool and the next request.
    # 即使用量报告不完整，已知分项也可能超限。必须在执行工具和再次请求前停止。
    excess = {"reasoning_tokens": 101}
    for partial in [
        {"output_tokens": 101}, dict(USAGE, total_tokens=0, output_tokens=101),
        {"input_tokens": 100, "output_tokens_details": excess},
        {"input_tokens": 100, "output_tokens": 90, "output_tokens_details": excess},
        dict(USAGE, input_tokens_details=None, output_tokens_details=excess),
        {"input_tokens": 100, "total_tokens": 201},
        {"output_tokens": 50, "total_tokens": 100051},
        {"total_tokens": 100101},
        {"output_tokens": 50, "input_tokens_details": {"cached_tokens": 100001}},
        dict(USAGE, input_tokens_details={"cached_tokens": 90000, "cache_write_tokens": 10001}),
        dict(USAGE, input_tokens_details={"cached_tokens": 2**64 - 1, "cache_write_tokens": 1}),
    ]:
        error, _ = run((200, dict(tool[1], usage=partial)), MINT_MAX_OUTPUT_TOKENS="100")
        assert "Reported usage exceeded" in error and "read_file" not in error and "usage unconfirmed" in error, partial
    error, _ = run((200, dict(tool[1], usage={"total_tokens": 100101})), MINT_TURN_OUTPUT_TOKENS="100")
    assert "Reported usage exceeded" in error and "read_file" not in error
    # At the exact limit, details are included in their totals. Derived values stay unconfirmed.
    # 刚好达到上限时，分项不重复计入总数。推算用量仍需保留预留额度。
    exact = dict(USAGE, output_tokens_details={"reasoning_tokens": 100})
    log, _ = run((200, dict(final[1], usage=exact)), success=True, MINT_MAX_OUTPUT_TOKENS="100")
    assert "Est. $0.000930/" in log and "unconfirmed" not in log
    partial = {"input_tokens": 100, "total_tokens": 150, "output_tokens_details": {"reasoning_tokens": 50}}
    log, _ = run((200, dict(final[1], usage=partial)), success=True, MINT_MAX_OUTPUT_TOKENS="100")
    assert "Output 100/" in log and "usage unconfirmed" in log
    error, _ = run((200, dict(final[1], status="incomplete")))
    assert "$0.000930" in error and "unconfirmed" not in error
    error, _ = run((429, {}))
    assert "429" in error and "usage unconfirmed" in error


if __name__ == "__main__":
    run_scripted(test_budget)
