"""Exercise a minimal Responses gateway, including role and credential isolation.
验证精简的 Responses 网关请求，以及不同角色与密钥之间的隔离。
"""

from support.cli import isolated_env, run_cli
from support.loopback import HeaderEndpoint, run_scripted
from support.responses import CALL, KEY, MESSAGE, answer, call, check_replay, completed


def test_compatible(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}/v1"
    gateway_key = "fake-gateway-key"
    env = isolated_env(root, MINT_PROVIDER="openai-compatible", MINT_COMPAT_MODEL="local",
                       MINT_COMPAT_BASE_URL=base, MINT_PRICE_PER_MTOK="0,0,0", OPENAI_API_KEY=KEY,
                       OPENAI_BASE_URL=base)
    (root / "note.txt").write_text("evidence", encoding="utf-8")

    def run(*replies, flags=(), fail=False, **options):
        server.headers = []
        args = flags if "--models" in flags else (*flags, "inspect")
        result = run_cli(mint, root, server, *args, env=env, replies=replies, extra_env=options)
        assert (result.returncode != 0) == fail, result
        assert all(path == "/v1/responses" for path, _, _ in server.calls)
        for key in (KEY, gateway_key):
            assert key not in result.stdout + result.stderr
        return result

    # The second request must replay the call and prohibit new tools even without tool_choice.
    # 第二次请求必须回放调用，即使网关不支持 tool_choice 也不能再执行工具。
    final = completed(MESSAGE)
    result = run(completed(CALL), final, MINT_MAX_STEPS="2", MINT_COMPAT_API_KEY=gateway_key)
    assert result.stdout == "found it\n" and "$0.000000" in result.stderr
    (_, auth, first), (_, last_auth, last) = server.calls
    assert auth is None and last_auth is None
    required = {"model", "instructions", "input", "max_output_tokens", "store"}
    assert set(first) == required | {"tools"} and set(last) == required
    assert first["store"] is False and last["store"] is False and first["model"] == "local"
    assert first["max_output_tokens"] == 4096
    assert all("strict" not in tool for tool in first["tools"])
    read = next(tool for tool in first["tools"] if tool["name"] == "read_file")
    assert read["parameters"]["required"] == ["path"]
    assert check_replay(first["input"], last["input"], [CALL]) == {"call_1": "1: evidence\n"}
    rejected = run(completed(CALL), fail=True, MINT_MAX_CALLS="0")
    assert "final answer" in rejected.stderr and "read_file" not in rejected.stderr
    assert "400" in run((400, {}), fail=True).stderr

    # Same URL, distinct providers. Never borrow the official key or guess a gateway rate.
    # 即使两个服务地址相同，也不能借用官方密钥或猜测网关费率。
    for name in ("MINT_COMPAT_BASE_URL", "MINT_COMPAT_MODEL", "MINT_PRICE_PER_MTOK"):
        assert name in run(fail=True, **{name: None}).stderr
    paid = {"MINT_PRICE_PER_MTOK": "1,0,2"}
    assert "MINT_COMPAT_API_KEY" in run(fail=True, **paid).stderr

    # Reuse all measured input, including cache hits, and reserve every new encoded byte.
    # 复用包含缓存命中的完整输入计数，并为每个新增编码字节预留额度。
    tool = completed(CALL)
    result = run(tool, final, MINT_COMPAT_API_KEY=gateway_key, **paid)
    first_size, second_size = (int(headers["Content-Length"]) for headers in server.headers)
    expected = 1000 + second_size - first_size + 256
    assert "Measured input prefix" in result.stderr and f"Last input reservation {expected} tokens" in result.stderr

    # Without usage, one token below two full reservations must prevent the second HTTP request.
    # 缺少用量时，两次完整预留所需的额度只差一个 token 也必须阻止第二次 HTTP 请求。
    missing = (200, dict(tool[1], usage=None))
    def est_body(body):
        import json
        raw = json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode()
        asc = sum(1 for b in raw if b < 128)
        return (asc + 2) // 3 + (len(raw) - asc) + 256
    est_total = sum(est_body(body) for _, _, body in server.calls)
    blocked = run(missing, fail=True, MINT_COMPAT_API_KEY=gateway_key, **paid,
                  MINT_TURN_INPUT_TOKENS=str(est_total - 1))
    assert "usage unconfirmed" in blocked.stderr and "input budget exceeded" in blocked.stderr

    flags = ("--provider", "openai", "--delegate", "--subagent-provider", "openai-compatible")
    rates = {**paid, "MINT_SUBAGENT_PRICE_PER_MTOK": "1,0,2"}
    assert "MINT_COMPAT_API_KEY" in run(flags=flags, fail=True, **rates).stderr
    task = call("job", "delegate_task", task="read the note")
    run(completed(task), answer("child"), final, flags=flags, MINT_COMPAT_API_KEY=gateway_key, **rates)
    assert [auth for _, auth, _ in server.calls] == ["Bearer " + k for k in (KEY, gateway_key, KEY)]
    assert ["include" in body for _, _, body in server.calls] == [True, False, True]
    # A child can use only slot-specific settings, without a global gateway base or key.
    # 子代理可仅靠自己的配置连接网关，无需全局网关地址和密钥。
    run(completed(task), answer("child"), final, flags=flags, MINT_COMPAT_BASE_URL=None,
        MINT_COMPAT_MODEL=None, MINT_SUBAGENT_BASE_URL=base, MINT_SUBAGENT_MODEL="worker",
        MINT_SUBAGENT_PRICE_PER_MTOK="0,0,0", **paid)
    assert server.calls[1][1] is None and server.calls[1][2]["model"] == "worker"
    models = run(flags=("--delegate", "--parallel-subagents", "--models")).stdout
    assert models.count("local (Responses-compatible)") == 3 and base not in models
    run(final, flags=("--session", "gateway"))
    run(flags=("--provider", "openai", "--resume", "gateway"), fail=True)


if __name__ == "__main__":
    run_scripted(test_compatible, HeaderEndpoint)
