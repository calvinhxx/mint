"""Check native Messages requests, tool replay and accounting on a loopback server.
通过本地回环服务验证原生 Messages 请求、工具回放与用量统计。
"""

import subprocess

from support.cli import isolated_env, run_cli
from support.loopback import HeaderEndpoint, run_scripted
from support.messages import replay, reply, text, tool


def test_messages(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    env = isolated_env(root, MINT_PROVIDER="anthropic", ANTHROPIC_BASE_URL=base,
                       ANTHROPIC_MODEL="claude-test", ANTHROPIC_API_KEY="mock-anthropic-key",
                       OPENAI_API_KEY="mock-openai-key", OPENAI_BASE_URL=base + "/other",
                       MINT_PRICE_PER_MTOK="1,0.1,3,1.25")

    def run(*replies, flags=(), fail=False, question="inspect", expected="已检查", **settings):
        server.headers = []
        result = run_cli(mint, root, server, *flags, question, env=env, replies=replies, extra_env=settings)
        assert (result.returncode != 0) == fail, result.stderr
        assert result.stdout == ("" if fail else expected + "\n"), result.stdout
        for private in ("mock-anthropic-key", "mock-openai-key", "private-", "secret-signature"):
            assert private not in result.stderr
        for headers, (path, authorization, body) in zip(server.headers, server.calls):
            assert path == "/v1/messages" and authorization is None
            if settings.get("MINT_PRICE_PER_MTOK", env["MINT_PRICE_PER_MTOK"]) == "0,0,0":
                assert "x-api-key" not in headers
            else:
                assert headers.get_all("x-api-key") == ["mock-anthropic-key"]
            assert headers["anthropic-version"] == "2023-06-01"
            assert text(body["system"]) and body["max_tokens"] > 0 and not body.get("stream", False)
            assert body["cache_control"] == {"type": "ephemeral"}
            assert not {"input", "instructions", "max_output_tokens", "store", "include",
                        "parallel_tool_calls", "prompt_cache_key"} & body.keys()
            assert all(key not in str(body) for key in ("mock-anthropic-key", "mock-openai-key"))
        return result.stderr, [body for _, _, body in server.calls]

    end = reply({"type": "text", "text": "已检查"})
    log, (first,) = run(end, flags=("--provider", "anthropic", "--model", "chosen"), MINT_PROVIDER=None)
    assert first["model"] == "chosen" and first["max_tokens"] == 4096
    assert len(first["messages"]) == 1 and first["messages"][0]["role"] == "user"
    assert text(first["messages"][0]["content"]) == "inspect"
    tools = {t["name"]: t["input_schema"] for t in first["tools"]}
    assert set(tools) == {"read_file", "list_files", "find_files", "search", "update_plan"}
    assert set(tools["read_file"]["properties"]) == {"path", "offset", "limit"}
    assert tools["read_file"]["required"] == ["path"]
    assert tools["update_plan"]["properties"]["steps"]["items"]["type"] == "object"
    # Input totals include 400 ordinary tokens, 200 writes and 400 reads. Each is charged once.
    # 总输入包括 400 个普通 token、200 个写入和 400 个读取，每个 token 只计费一次。
    for field in ("Requests 1/8", "Input 1000/100000", "Cached 400 (40.0%)", "Output 100/8192", "$0.000990"):
        assert field in log, log
    _, (body,) = run(end, ANTHROPIC_MODEL="claude-opus-4-7")
    assert "thinking" not in body and "output_config" not in body
    for model, effort in (("claude-sonnet-4-6", "low"), ("claude-opus-4-7", "xhigh"),
                          ("claude-opus-5-6", "max")):
        _, (body,) = run(end, flags=("--reasoning-effort", effort), ANTHROPIC_MODEL=model)
        assert body["thinking"] == {"type": "adaptive"} and body["output_config"] == {"effort": effort}
    _, (body,) = run(end, flags=("--reasoning-effort", "off"), ANTHROPIC_MODEL="claude-sonnet-4-6")
    assert body["thinking"] == {"type": "disabled"} and "output_config" not in body
    _, (body,) = run(end, flags=("--reasoning-effort", "high"), ANTHROPIC_MODEL="claude-sonnet-4-5")
    assert body["thinking"] == {"type": "enabled", "budget_tokens": 3072} and "output_config" not in body
    _, (body,) = run(end, flags=("--reasoning-effort", "high"), ANTHROPIC_MODEL="claude-sonnet-4-5",
                     MINT_CONTEXT_TOKENS="8192")
    assert body["max_tokens"] == 2048 and body["thinking"]["budget_tokens"] == 1024
    log, _ = run(end, MINT_PRICE_PER_MTOK="0,0,0")
    assert "Est. $0.000000/" in log and "Input 1000/" in log
    run(reply({"type": "text", "text": "Declined."}, stop="refusal"), expected="Declined.")
    run(reply(stop="refusal"), expected="The model declined this request.")

    task = reply(tool("job", "delegate_task", task="inspect folder"), stop="tool_use")
    report = reply({"type": "text", "text": "child report"})
    log, (parent, child, followup) = run(task, report, end, flags=("--delegate", "--model", "chosen"),
                                         OPENAI_API_KEY=None, OPENAI_BASE_URL=None)
    assert parent["model"] == child["model"] == followup["model"] == "chosen"
    assert {t["name"] for t in child["tools"]} == {"list_files", "find_files", "read_file", "search"}
    assert child["messages"] == [{"role": "user", "content": "inspect folder"}]
    assert "Requests 3/8" in log and "$0.002970" in log

    # After compaction, use a valid Messages role for the notice and retain the new question.
    # 压缩历史后，为省略提示使用 Messages 支持的角色，并保留本轮问题。
    run(end, flags=("--session", "history"), question="a" * 9000)
    log, (resumed,) = run(end, flags=("--resume", "history"), MINT_CONTEXT_BYTES="6000")
    question, = resumed["messages"]
    assert question["role"] == "user" and "omitted" in question["content"]
    assert question["content"].endswith("\n\ninspect") and "Exchanges omitted 1" in log

    # Invalid cache counters keep the entire reservation. Omitted zero details can be reconciled.
    # 缓存计数无效时保留整笔预留，省略零值明细时可根据合计结算。
    usage = end[1]["usage"]
    creation = {"ephemeral_5m_input_tokens": 200, "ephemeral_1h_input_tokens": 0}
    for overrides in ({"cache_read_input_tokens": -1}, {"cache_creation_input_tokens": "0"},
                      {"input_tokens": None}, {"output_tokens": 0},
                      {"cache_creation": dict(creation, ephemeral_5m_input_tokens=201)}):
        log, _ = run((200, dict(end[1], usage={**usage, **overrides})))
        assert "usage unconfirmed" in log and "Cached n/a" in log and "Output 4096/" in log
    log, _ = run((200, dict(end[1], usage=dict(usage, cache_creation=creation, input_tokens=0))))
    assert "Cached 400 (66.7%)" in log and "$0.000590" in log
    for details in ({"ephemeral_5m_input_tokens": 200}, {"ephemeral_1h_input_tokens": 0}):
        log, _ = run((200, dict(end[1], usage=dict(usage, cache_creation=details))))
        assert "$0.000990" in log and "unconfirmed" not in log
    inferred = dict(usage, cache_creation=creation)
    del inferred["cache_creation_input_tokens"]
    log, _ = run((200, dict(end[1], usage=inferred)))
    assert "$0.000990" in log and "unconfirmed" not in log
    inferred["cache_creation"] = {"ephemeral_5m_input_tokens": 200}
    log, _ = run((200, dict(end[1], usage=inferred)))
    assert "$0.000990" in log and "unconfirmed" not in log
    for key in ("cache_creation_input_tokens", "cache_read_input_tokens"):
        log, _ = run((200, dict(end[1], usage={**usage, key: None})))
        assert "Output 100/" in log and "usage unconfirmed" in log and "Cached n/a" in log, log
    log, _ = run((200, dict(end[1], usage=dict(usage, cache_creation_input_tokens=None, cache_creation=creation))))
    assert "$0.000990" in log and "unconfirmed" not in log, log
    for missing in ({"output_tokens": 10}, {"input_tokens": 400, "output_tokens": 10},
                    {"input_tokens": 400, "output_tokens": 10, "cache_read_input_tokens": 0}):
        log, _ = run((200, dict(end[1], usage=missing)))
        assert "Output 10/" in log and "usage unconfirmed" in log and "Cached n/a" in log
        assert "Input 400/" not in log and "Input 0/" not in log
    # Without ordinary input, charge at least the reported reads and writes, counting writes once.
    # 普通输入缺失时，至少预留已报告的缓存读写量，写入量仅计一次。
    known = {"cache_read_input_tokens": 100, "cache_creation_input_tokens": 50000,
             "cache_creation": {"ephemeral_5m_input_tokens": 50000}, "output_tokens": 10}
    log, _ = run((200, dict(end[1], usage=known)), MINT_RUN_USD="0.1")
    assert "Input 50100/" in log and "Output 10/" in log and "usage unconfirmed" in log, log
    assert "Confirmed est. $0.000030  Reserved $0.062625" in log and "Remaining $0.037345" in log, log

    (root / "note.txt").write_text("private-note", encoding="utf-8")
    read = tool("read", "read_file", path="note.txt")
    short = dict(reply(read, stop="tool_use")[1], usage={"input_tokens": 400, "output_tokens": 10})
    limits = {"MINT_MAX_OUTPUT_TOKENS": "110", "MINT_TURN_OUTPUT_TOKENS": "110"}
    log, (initial, next_call) = run((200, short), end, **limits)
    assert initial["max_tokens"] == 110 and next_call["max_tokens"] == 100
    assert "Requests 2/8" in log and "Output 110/110" in log
    # Missing cache totals keep both the first hold and the full follow-up estimate.
    # 缓存总数缺失时，保留首个请求的预留，后续请求按全量估算。
    assert "usage unconfirmed" in log and "Measured input prefix" not in log, log
    import json
    def est_body(body):
        raw = json.dumps(body, ensure_ascii=False, separators=(",", ":")).encode()
        asc = sum(1 for b in raw if b < 128)
        return (asc + 2) // 3 + (len(raw) - asc) + 256
    full = est_body(initial) + est_body(next_call)
    log, _ = run((200, short), fail=True, MINT_TURN_INPUT_TOKENS=str(full - 1), **limits)
    assert "input budget" in log and "Requests 1/8" in log, log

    batch = [{"type": "thinking", "thinking": "private-thought", "signature": "secret-signature"},
             {"type": "text", "text": "checking"},
             tool("plan", "update_plan", steps=[{"step": "Inspect", "status": "in_progress"}], explanation=None),
             read, tool("same", "read_file", path="note.txt", offset=1, limit=100),
             tool("bad", "read_file", path="missing.txt")]
    log, (before, after) = run(reply(*batch, stop="tool_use"), end, MINT_MAX_CALLS="4",
                                MINT_MAX_OUTPUT_TOKENS="128", MINT_TURN_OUTPUT_TOKENS="200")
    assert before["model"] == after["model"] == "claude-test"
    assert before["max_tokens"] == 128 and after["max_tokens"] == 100
    assert after["tool_choice"]["type"] == "none" and after["messages"][:-2] == before["messages"]
    plan, original, duplicate, error = replay(after["messages"], batch)
    assert "Plan 0/1" in text(plan["content"]) and "checking" in log
    assert text(original["content"]) == "1: private-note\n" and not original.get("is_error")
    assert "call_id=read" in text(duplicate["content"]) and error["is_error"] is True
    assert "Requests 2/8" in log and "$0.001980" in log
    # Count all 400 ordinary, 400 read and 200 written tokens, plus the new blocks and answer controls.
    # 计入全部 400 个普通输入、400 个缓存读取和 200 个缓存写入 token，再加上新增内容块和作答控制字段。
    first_bytes, second_bytes = (int(headers["Content-Length"]) for headers in server.headers)
    estimate = 1000 + second_bytes - first_bytes + 256
    assert "Measured input prefix" in log and f"Last input reservation {estimate} tokens" in log, log

    # Compact only the old result. Keep both assistant blocks and the latest result intact.
    # 只压缩旧的工具结果，完整保留两次助手返回的内容块以及最新的工具结果。
    large = "开头" + "字" * 2100 + "结尾"
    (root / "note.txt").write_text(large, encoding="utf-8")
    (root / "other.txt").write_text("b" * 6500, encoding="utf-8")
    other = tool("next", "read_file", path="other.txt")
    log, (_, full, short) = run(reply(read, stop="tool_use"), reply(other, stop="tool_use"), end,
                                MINT_CONTEXT_BYTES="11000")
    assert text(replay(full["messages"], [read])[0]["content"]) == f"1: {large}\n"
    excerpt = text(replay(short["messages"][:-2], [read])[0]["content"])
    assert "context compacted" in excerpt and "开头" in excerpt and "结尾" in excerpt
    assert text(replay(short["messages"], [other])[0]["content"]) == "1: " + "b" * 6500 + "\n"
    assert "Tool results shortened 1" in log

    # Rejected configurations and incomplete replies must never dispatch tools.
    # 配置无效或回复不完整时，不能执行任何工具。
    for bad in ({"ANTHROPIC_API_KEY": None}, {"ANTHROPIC_API_KEY": "bad\r\nheader"},
                {"MINT_PRICE_PER_MTOK": None}, {"ANTHROPIC_BASE_URL": base + "?debug"}):
        run(fail=True, **bad)
    for bad in (reply(read, stop="max_tokens"), reply(read, stop=None), reply(read, stop="end_turn"),
                reply(read, stop="refusal"),
                reply(read, stop="pause_turn"), reply({"type": "text", "text": "partial"}, stop="tool_use"),
                reply(dict(read, input="private-invalid"), stop="tool_use"),
                (200, b'{"private-broken":'), (401, {"error": {"message": "private-error"}})):
        log, _ = run(bad, fail=True)
        assert "read_file" not in log
    log, _ = run(reply(read, stop="tool_use", output=101), fail=True, MINT_MAX_OUTPUT_TOKENS="100")
    assert "exceeded" in log and "read_file" not in log, log
    for partial in ({"input_tokens": 400, "output_tokens": 101},
                    {"cache_read_input_tokens": 2**64 - 1, "input_tokens": 1, "output_tokens": 10},
                    {"cache_creation": {"ephemeral_5m_input_tokens": 2**64 - 1,
                                        "ephemeral_1h_input_tokens": 1}},
                    {"cache_creation_input_tokens": 200, "cache_creation": {"ephemeral_5m_input_tokens": 100001}},
                    {"input_tokens": 400, "cache_read_input_tokens": 99999,
                     "cache_creation_input_tokens": 2**64 - 1, "output_tokens": 100},
                    {"input_tokens": 99900, "cache_read_input_tokens": 101}):
        msg = dict(reply(read, stop="tool_use")[1], usage=partial)
        log, _ = run((200, msg), fail=True, MINT_TURN_OUTPUT_TOKENS="100")
        assert "exceeded" in log and "usage unconfirmed" in log and "read_file" not in log, log

    for flags in (("--provider", "unknown"), ("--subagent-provider", "openai"),
                  ("--provider", "openai", "--provider", "anthropic"),
                  ("--delegate", "--subagent-provider", "unknown")):
        run(flags=flags, fail=True)
    run(end, flags=("--provider", "anthropic"), MINT_PROVIDER="bad", MINT_SUBAGENT_PROVIDER="bad")

    offline = {k: v for k, v in env.items() if k in ("HOME", "SystemRoot")}
    for flags, expected in (
            (("--provider", "anthropic"), ["claude-sonnet-5-5 (Messages)", "2.000,0.100,10.000,2.500"]),
            (("--delegate", "--subagent-provider", "anthropic", "--subagent-model", "claude-haiku-5-5"),
             ["gpt-5.4-mini (Responses)", "claude-haiku-5-5 (Messages)", "0.100,0.010,0.500,0.125",
              "long context above 100000", "separate endpoint"]),
            (("--provider", "anthropic", "--delegate", "--subagent-provider", "openai"),
             ["Main      claude-sonnet-5-5", "Subagent  gpt-5.4-mini"])):
        result = subprocess.run([mint, *flags, "--models"], cwd=root, env=offline, input="",
                                encoding="utf-8", capture_output=True, timeout=5)
        assert result.returncode == 0 and not result.stderr and all(t in result.stdout for t in expected)


if __name__ == "__main__":
    run_scripted(test_messages, HeaderEndpoint)
