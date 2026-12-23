"""Check native Gemini replay, accounting and isolation on loopback.
在回环服务中验证 Gemini 原生回放、计费和隔离。
"""

from support.cli import isolated_env, run_cli
from support.gemini import USAGE, read, reply
from support.loopback import HeaderEndpoint, run_scripted
from support.responses import MESSAGE, call, completed


def exercise(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    key = "private-gemini-key"
    env = isolated_env(root, MINT_HOME=str(root / "state"), MINT_PROVIDER="google", GEMINI_MODEL="gemini-test",
                       GEMINI_API_KEY=key, GEMINI_BASE_URL=base + "/v1beta", MINT_PRICE_PER_MTOK="1,0.1,3",
                       OPENAI_BASE_URL=base + "/v1", OPENAI_API_KEY="private-openai-key")
    (root / "note.txt").write_text("evidence", encoding="utf-8")
    (root / "AGENTS.md").write_text("Keep the public API.", encoding="utf-8")

    def run(*replies, flags=(), fail=False, question="inspect", **settings):
        server.headers = []
        result = run_cli(mint, root, server, *flags, question, env=env, extra_env=settings, replies=replies)
        assert (result.returncode != 0) == fail, result
        assert "private-" not in result.stdout + result.stderr, result
        for (path, auth, body), headers in zip(server.calls, server.headers):
            assert "private-" not in path
            if path == "/v1/responses":
                assert auth == "Bearer private-openai-key" and "x-goog-api-key" not in headers
                continue
            model = settings.get("GEMINI_MODEL", "gemini-test")
            assert path == f"/v1beta/models/{model}:generateContent" and auth is None
            assert "x-api-key" not in headers
            assert headers.get("x-goog-api-key") == (None if settings.get("MINT_PRICE_PER_MTOK") == "0,0,0" else key)
            assert not {"model", "messages", "input", "stream", "max_tokens", "cachedContent"} & body.keys()
            assert body["generationConfig"]["maxOutputTokens"] >= 16
        return result, [body for _, _, body in server.calls]

    end = reply({"text": "done"})
    signed = [dict(read("note.txt"), thoughtSignature="private-signature"),
              read("missing.txt", id="named")]
    first = reply({"thought": True, "text": "private-thinking"}, *signed)
    result, (before, after) = run(first, end, MINT_MAX_STEPS="2")
    assert result.stdout == "done\n"
    assert "Input 2000/" in result.stderr and "Cached 800 (40.0%)" in result.stderr
    assert "Output 200/" in result.stderr and "$0.001880" in result.stderr
    assert "Keep the public API." in before["contents"][0]["parts"][0]["text"]
    assert "Keep the public API." not in str(before["systemInstruction"])
    functions = {item["name"]: item for item in before["tools"][0]["functionDeclarations"]}
    assert functions["read_file"]["parametersJsonSchema"]["required"] == ["path"]
    assert after["contents"][:-2] == before["contents"] and before["tools"] == after["tools"]
    assert "toolConfig" not in before and after["toolConfig"] == {"functionCallingConfig": {"mode": "NONE"}}
    model, user = after["contents"][-2:]
    assert model == first[1]["candidates"][0]["content"] and user["role"] == "user"
    ok, failed = (p["functionResponse"] for p in user["parts"][:2])
    assert ok == {"name": "read_file", "response": {"output": "1: evidence\n"}}
    assert failed["name"] == "read_file" and failed["id"] == "named" and failed["response"]["error"]
    result, _ = run(first, reply(read("note.txt")), fail=True, MINT_MAX_STEPS="2")
    assert "during the final answer" in result.stderr

    assert "read_files" not in functions

    # Older Gemini requests count tokens. Current models use a named level, without a budget.
    # 旧版 Gemini 通过 token 数控制推理，新版模型仅发送档位。
    _, (body,) = run(end, GEMINI_MODEL="gemini-3.1-pro-preview")
    assert "thinkingConfig" not in body["generationConfig"]
    for model, effort, config in (("gemini-2.5-flash", "off", {"thinkingBudget": 0}),
                                  ("gemini-2.5-flash", "medium", {"thinkingBudget": 4096}),
                                  ("gemini-3.1-flash-lite", "minimal", {"thinkingLevel": "MINIMAL"}),
                                  ("gemini-3.1-pro-preview", "low", {"thinkingLevel": "LOW"}),
                                  ("gemini-4-neon", "xhigh", {"thinkingLevel": "XHIGH"})):
        _, (body,) = run(end, flags=("--reasoning-effort", effort), GEMINI_MODEL=model)
        assert body["generationConfig"]["thinkingConfig"] == config

    # Retire a signed exchange and verify that the summary gets its own charged, tool-free request.
    # 归档签名工具轮次，验证摘要使用独立计费且不含工具的请求。
    run(first, end, flags=("--session", "review"), question="Keep CEDAR-42.")
    main = reply({"text": "final"}, usage=dict(USAGE, promptTokenCount=5100, totalTokenCount=5200))
    note = reply({"text": "Retain CEDAR-42 for regression."})
    result, (resumed, summary) = run(main, note, flags=("--session", "review", "--summary", "semantic"),
                                     MINT_CONTEXT_TOKENS="8192", MINT_RUN_USD="0.02")
    assert [m["role"] for m in resumed["contents"]] == ["user", "model", "user"]
    assert "tools" not in summary and summary["generationConfig"]["maxOutputTokens"] <= 512
    assert "CEDAR-42" in str(summary) and "Keep the public API." not in str(summary)
    assert "private-" not in str((resumed, summary)) and "evidence" not in str(summary)
    assert "Summary (included)" in result.stderr and "$0.005980" in result.stderr
    _, (resumed,) = run(end, flags=("--resume", "review", "--summary", "semantic"))
    assert "Retain CEDAR-42 for regression." in str(resumed)
    assert resumed["contents"][0]["role"] == "user"

    # Never execute a call from a truncated or over-budget candidate.
    # 截断或超出预算的候选响应始终不能触发工具。
    for bad in (reply(*signed, reason="MAX_TOKENS"), reply(*signed, reason="SAFETY"),
                reply(*signed, reason="MALFORMED_FUNCTION_CALL"), reply(*signed, reason=""),
                reply({"functionCall": {"name": "read_file", "args": "private-bad-args"}}),
                reply(*signed, usage=dict(USAGE, thoughtsTokenCount=41, totalTokenCount=1101))):
        result, _ = run(bad, fail=True, MINT_MAX_OUTPUT_TOKENS="100")
        assert "read_file" not in result.stderr
    for model in ("../other", "models/other", "gemini-test?key=bad", "gemini-test:generateContent"):
        result, _ = run(fail=True, GEMINI_MODEL=model)
        assert "Invalid Gemini model" in result.stderr
    run(fail=True, GEMINI_API_KEY=None)
    run(fail=True, MINT_PRICE_PER_MTOK=None)
    run(end, GEMINI_API_KEY=None, MINT_PRICE_PER_MTOK="0,0,0", MINT_RUN_USD="0")
    # Cache reads still receive their discount. Unknown writes take the full configured rate.
    # 命中缓存时仍按读取价计费，未区分的写入按配置的较高费率预留和结算。
    result, (body,) = run(end, GEMINI_MODEL="gemini-4-neon")
    assert body["cacheControl"] == {"mode": "OFF"} and "$0.000940" in result.stderr
    result, (body,) = run(end, GEMINI_MODEL="gemini-4-neon", MINT_PRICE_PER_MTOK="1,0.1,3,1.25")
    assert "cacheControl" not in body and "$0.001090" in result.stderr

    # Hold earlier usage until fully confirmed, including when a cached prefix is plausible.
    # 即使前缀可能命中缓存，也要保留先前未完全确认的预留。
    result, _ = run(reply(read("note.txt"), usage=None), end, MINT_MAX_OUTPUT_TOKENS="128")
    assert "usage unconfirmed" in result.stderr and "Measured input prefix" not in result.stderr
    (root / "note.txt").write_text("x" * 10000, encoding="utf-8")
    batch = reply(read("note.txt"))
    result, _ = run(batch, end, MINT_MAX_OUTPUT_TOKENS="128")
    old, new = (int(h["Content-Length"]) for h in server.headers)
    reserved = 1000 + new - old + 256
    assert f"Last input reservation {reserved} tokens" in result.stderr
    # No speculative cache discount. The last 16 tokens must cover visible and thinking tokens together.
    # 不提前抵扣缓存费用。最后 16 个 token 由可见输出与思考共同使用。
    bound = 940000 + reserved * 1000 + 16 * 3000
    cheap = reply({"text": "done"}, usage=dict(USAGE, candidatesTokenCount=6, thoughtsTokenCount=10,
                                               totalTokenCount=1016))
    result, (_, last) = run(batch, cheap, MINT_MAX_OUTPUT_TOKENS="128", MINT_RUN_USD=f"{bound / 1e9:.9f}")
    assert last["generationConfig"]["maxOutputTokens"] == 16 and "Output 116/" in result.stderr
    result, _ = run(batch, fail=True, MINT_MAX_OUTPUT_TOKENS="128", MINT_RUN_USD=f"{(bound - 1) / 1e9:.9f}")
    assert "Run cost budget exceeded" in result.stderr

    # Each role uses its own API key and price. The parent pays the combined cost.
    # 每个角色使用独立的 API 密钥和单价，主代理承担合计费用。
    delegate = completed(call("task", "delegate_task", task="inspect note"))
    flags = ("--provider", "openai", "--model", "parent", "--delegate", "--subagent-provider", "google")
    result, (_, child, parent) = run(delegate, end, completed(MESSAGE), flags=flags,
                                     MINT_SUBAGENT_PRICE_PER_MTOK="2,0.2,6")
    assert "functionDeclarations" in child["tools"][0] and "contents" not in parent
    assert "$0.003760" in result.stderr and "Requests 3/8" in result.stderr

    job = reply({"functionCall": {"name": "delegate_task", "args": {"task": "inspect note"}},
                 "thoughtSignature": "private-job"})
    flags = ("--delegate", "--subagent-provider", "openai", "--subagent-model", "worker")
    result, (_, child, parent) = run(job, completed(MESSAGE), end, flags=flags,
                                     MINT_SUBAGENT_PRICE_PER_MTOK="2,0.2,6", MINT_TURN_OUTPUT_TOKENS="300")
    assert "private-job" not in str(child) and "private-job" in str(parent)
    assert child["max_output_tokens"] == 200 and parent["generationConfig"]["maxOutputTokens"] == 100
    assert "Output 300/300" in result.stderr and "$0.003760" in result.stderr


if __name__ == "__main__":
    run_scripted(exercise, HeaderEndpoint)
