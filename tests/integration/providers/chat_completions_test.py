"""Check OpenAI Chat Completions requests, replay, accounting and isolation.
验证 OpenAI Chat Completions 请求、回放、用量统计与凭据隔离。
"""

from support.chat import chat_call, chat_reply
from support.cli import isolated_env, run_cli
from support.loopback import HeaderEndpoint, run_scripted
from support.responses import KEY as OPENAI_KEY, answer as resp_answer, call as resp_call, completed as resp_completed


CHAT_KEY = "mock-chat-key"


def test_chat_completions(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}/v1"
    env = isolated_env(root, MINT_PROVIDER="openai-chat", MINT_CHAT_MODEL="chat-test",
                       MINT_CHAT_BASE_URL=base, MINT_CHAT_API_KEY=CHAT_KEY, OPENAI_API_KEY=OPENAI_KEY,
                       OPENAI_BASE_URL=base, MINT_PRICE_PER_MTOK="1,0.1,3")
    (root / "note.txt").write_text("chat-evidence", encoding="utf-8")

    def run(*replies, flags=(), fail=False, question="inspect", expected="已检查", **settings):
        server.headers = []
        args = flags if "--models" in flags else (*flags, question)
        result = run_cli(mint, root, server, *args, env=env, replies=replies, extra_env=settings)
        assert (result.returncode != 0) == fail, result.stderr
        if "--models" not in flags:
            assert result.stdout == ("" if fail else expected + "\n"), result.stdout
        for secret in (CHAT_KEY, OPENAI_KEY, "private-thought"):
            assert secret not in result.stdout + result.stderr
        return result.stdout, result.stderr, [body for _, _, body in server.calls]

    # Multi-step tool replay preserves reasoning_content and omits tools on answer-only step.
    # 多步工具回放保留 reasoning_content，并在仅回答步骤省略 tools 字段。
    read = chat_call("call_read", "read_file", '{"path":"note.txt"}')
    bad = chat_call("call_bad", "read_file", '{"path":"missing.txt"}')
    first_reply = chat_reply(None, tool_calls=[read, bad], finish="tool_calls", reasoning="private-thought")
    final_reply = chat_reply("已检查")
    _, log, (first, second) = run(first_reply, final_reply, MINT_MAX_STEPS="2")
    assert all(path == "/v1/chat/completions" for path, _, _ in server.calls)
    assert all(auth == f"Bearer {CHAT_KEY}" for _, auth, _ in server.calls)
    assert first["model"] == "chat-test" and first["max_tokens"] == 4096 and not first.get("stream", False)
    assert "reasoning_effort" not in first
    assert first["messages"][0]["role"] == "system" and first["messages"][1] == {"role": "user", "content": "inspect"}
    tools = {t["function"]["name"]: t["function"] for t in first["tools"]}
    assert set(tools) == {"list_files", "find_files", "read_file", "search", "update_plan"}
    assert "strict" not in tools["read_file"]
    assert "tools" not in second
    assert second["messages"][2]["role"] == "assistant"
    assert second["messages"][2]["reasoning_content"] == "private-thought"
    assert second["messages"][3] == {"role": "tool", "tool_call_id": "call_read", "content": "1: chat-evidence\n"}
    assert second["messages"][4]["role"] == "tool" and second["messages"][4]["tool_call_id"] == "call_bad"
    assert second["messages"][4]["content"].startswith("Tool error: ")
    for field in ("Requests 2/2", "Input 2000/100000", "Cached 800 (40.0%)", "Output 200/8192", "$0.001880"):
        assert field in log, log

    for model, effort in (("gpt-5", "minimal"), ("gpt-5.4", "off"), ("gpt-5.4", "xhigh")):
        _, _, (body,) = run(final_reply, flags=("--model", model, "--reasoning-effort", effort))
        assert body["reasoning_effort"] == ("none" if effort == "off" else effort)
        assert "reasoning" not in body

    # Count the unchanged system message once in the measured prefix and the complete new replay by byte.
    # 不变的系统消息只计入实测前缀一次，新增回放则完整按字节预留。
    _, log, _ = run(first_reply, final_reply)
    first_size, second_size = (int(headers["Content-Length"]) for headers in server.headers)
    expected = 1000 + second_size - first_size + 256
    assert "Measured input prefix" in log and f"Last input reservation {expected} tokens" in log
    partial = (200, dict(first_reply[1], usage={"completion_tokens": 100, "total_tokens": 1100}))
    import json
    def est_body(body):
        raw = json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode()
        asc = sum(1 for b in raw if b < 128)
        return (asc + 2) // 3 + (len(raw) - asc) + 256
    est_total = est_body(first) + est_body(second)
    _, log, _ = run(partial, fail=True, MINT_TURN_INPUT_TOKENS=str(est_total - 1))
    assert "usage unconfirmed" in log and "input budget exceeded" in log

    # Free loopback route strips Authorization header.
    # 免费回环路由不发送 Authorization 请求头。
    _, free_log, _ = run(final_reply, MINT_PRICE_PER_MTOK="0,0,0")
    assert server.calls[0][1] is None and "$0.000000" in free_log

    # Refusal and content_filter handling.
    # 拒绝响应和 content_filter 处理。
    run(chat_reply(None, finish="content_filter"), expected="The model declined this request.")
    run(chat_reply(None, refusal="Cannot help."), expected="Cannot help.")

    # Fail-closed validation for length, inconsistent tool_calls, and bad usage counters.
    # 对 length、工具调用不一致及异常用量计数执行保守拒绝或保留预留。
    for bad_reply in (
        chat_reply("cut", finish="length"),
        chat_reply("none", finish="tool_calls"),
        chat_reply(None, tool_calls=[read], finish="content_filter"),
        (200, {"choices": []}),
    ):
        _, err_log, _ = run(bad_reply, fail=True)
        assert "read_file" not in err_log
    for bad_usage in (
        {"completion_tokens": 100, "total_tokens": 1100},
        {"prompt_tokens": 1000, "completion_tokens": 0, "total_tokens": 1000},
        {"prompt_tokens": 1000, "prompt_tokens_details": {"cached_tokens": 1001}, "completion_tokens": 100},
        {"prompt_tokens": 1000, "completion_tokens": 100, "total_tokens": 1200},
    ):
        _, u_log, _ = run(chat_reply("已检查", usage=bad_usage))
        assert "usage unconfirmed" in u_log, u_log

    # Context compaction retains the newest question with an omission notice.
    # 上下文压缩保留最新问题并插入省略提示。
    run(final_reply, flags=("--session", "chat-history"), question="a" * 9000)
    _, comp_log, (resumed,) = run(final_reply, flags=("--resume", "chat-history"), MINT_CONTEXT_BYTES="6000")
    assert resumed["messages"][0]["role"] == "system"
    assert resumed["messages"][1]["role"] == "user" and "omitted" in resumed["messages"][1]["content"]
    assert resumed["messages"][2] == {"role": "user", "content": "inspect"}
    assert "Exchanges omitted 1" in comp_log

    # Credential and session isolation from openai and openai-compatible.
    # 与 openai、openai-compatible 保持凭据和会话隔离。
    for missing in ("MINT_CHAT_BASE_URL", "MINT_CHAT_MODEL", "MINT_PRICE_PER_MTOK", "MINT_CHAT_API_KEY"):
        _, err_log, _ = run(fail=True, **{missing: None})
        assert missing in err_log, err_log
    run(flags=("--provider", "openai", "--resume", "chat-history"), fail=True)

    # Local --models output and mixed delegation with openai parent -> openai-chat child.
    # --models 本地检查以及 openai 主代理委派 openai-chat 子代理的混合调用。
    models_out, models_err, _ = run(flags=("--models",))
    assert "chat-test (Chat Completions)" in models_out and base not in models_out and not models_err
    task = resp_call("job", "delegate_task", task="read note")
    flags = ("--provider", "openai", "--delegate", "--subagent-provider", "openai-chat")
    run(resp_completed(task), chat_reply("child report"), resp_answer("已检查"),
        flags=flags, MINT_SUBAGENT_PRICE_PER_MTOK="1,0.1,3")
    assert [path for path, _, _ in server.calls] == [
        "/v1/responses", "/v1/chat/completions", "/v1/responses"]
    assert [auth for _, auth, _ in server.calls] == [
        f"Bearer {OPENAI_KEY}", f"Bearer {CHAT_KEY}", f"Bearer {OPENAI_KEY}"]

    # Reasoning OpenAI models on openai-chat emit max_completion_tokens instead of max_tokens.
    # openai-chat 下的推理模型使用 max_completion_tokens 而非 max_tokens。
    for reasoning_model in ("gpt-5-mini", "o3-mini"):
        _, _, (body,) = run(final_reply, MINT_CHAT_MODEL=reasoning_model)
        assert body["max_completion_tokens"] == 4096 and "max_tokens" not in body, body

    # Loopback Ollama runs with zero API key and zero explicit price configuration.
    # 回环地址的 Ollama 无需配置 API 密钥或价格即可直接运行。
    ollama_env = isolated_env(root, OLLAMA_BASE_URL=base)
    ollama_res = run_cli(mint, root, server, "--provider", "ollama", "--model", "qwen2.5-coder:7b",
                         "inspect", env=ollama_env, replies=[final_reply])
    assert ollama_res.returncode == 0 and ollama_res.stdout == "已检查\n", ollama_res
    assert server.calls[0][1] is None and "$0.000000" in ollama_res.stderr, ollama_res


if __name__ == "__main__":
    run_scripted(test_chat_completions, HeaderEndpoint)
