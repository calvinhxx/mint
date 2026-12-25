"""Exercise optional paid summaries and their fallback on local HTTP providers.
通过本地 HTTP 服务验证可选的付费语义摘要和回退机制。
"""

import json

from .fixtures import context_env, encoded, scripted_replies
from support.cli import run_cli
from support.loopback import run_scripted
from support.messages import reply
from support.responses import CALL, KEY, REASONING, USAGE, answer, call, completed


def test_semantic_summary(mint, root, server):
    project = root / "project"
    project.mkdir()
    (project / "note.txt").write_text("private-tool-result", encoding="utf-8")
    (project / "AGENTS.md").write_text("private-project-rule", encoding="utf-8")
    env = context_env(root, server, MINT_PRICE_PER_MTOK="1,0.1,2,1")

    constraint = "必须保留接口 JADE-17。"
    decision = "Decision: use parser MOON-91."
    memo = "Follow-up: review parser stability.\n验证路径 MEMO-53。"
    updated = "Carry forward MEMO-64."
    semantic = ("--summary", "semantic")
    main_answer = "main-answer-only"

    def observed(value=main_answer, *, provider="openai", tokens=27000):
        # The two APIs account for cached input differently. Report the same effective occupancy.
        # 两种协议对缓存输入的计算方式不同，这里模拟相同的上下文实际占用。
        if provider == "anthropic":
            status, body = reply({"type": "text", "text": value})
            usage = body["usage"]
            usage["input_tokens"] = tokens - usage["cache_creation_input_tokens"] - usage["cache_read_input_tokens"]
            return status, body
        status, body = answer(value) if isinstance(value, str) else value
        return status, dict(body, usage=dict(USAGE, input_tokens=tokens, total_tokens=tokens + USAGE["output_tokens"]))

    def run(question, *replies, provider="openai", flags=semantic, expected=main_answer, **settings):
        messages = provider == "anthropic"
        rates = "0,0,0" if provider == "openai-compatible" else env["MINT_PRICE_PER_MTOK"]
        result = run_cli(mint, project, server, "--provider", provider, "--session", "review", *flags, question,
                         env={**env, "MINT_HOME": str(root / provider), "MINT_PRICE_PER_MTOK": rates, **settings},
                         replies=scripted_replies(replies, messages))
        assert (result.returncode == 0) == (expected is not None), result
        assert result.stdout.strip() == (expected or ""), result
        assert all(path == ("/v1/messages" if messages else "/v1/responses") for path, _, _ in server.calls)
        for private in (KEY, "MEMO-53", "MEMO-64", "private-error", "private-refusal"):
            assert private not in result.stdout + result.stderr, result
        return result.stderr, [body for _, _, body in server.calls]

    def prepare(provider):
        # An evicted turn can contain intermediate tool output and opaque provider replay.
        # 被移出窗口的对话可能涉及中间工具输出和服务商专用回放数据。
        extra = [completed(REASONING, CALL)] if provider == "openai" else []
        run(constraint, *extra, decision, provider=provider, expected=decision)
        for i in range(1, 10):
            run(f"recent-question-{i}", f"recent-answer-{i}", provider=provider, expected=f"recent-answer-{i}")
        file, = (root / provider / "sessions").rglob("*.json")
        data = json.loads(file.read_bytes())
        assert "summary" not in data and len(data["exchanges"]) == 10
        return file

    def check_request(main, note):
        assert note["model"] == main["model"]
        assert not note.get("tools") and not note.get("stream")
        assert 16 <= note.get("max_output_tokens", note.get("max_tokens")) <= 512
        payload = encoded(note)
        assert constraint in payload and decision in payload
        assert "recent-question-1" in payload and "recent-answer-9" in payload
        for private in ("current-question", main_answer, "private-project-rule", "private-tool-result",
                        "call_1", "opaque", KEY):
            assert private not in payload, (private, payload)
        assert "private-project-rule" in encoded(main)

    def check_replay(body):
        items = body.get("input", body.get("messages"))
        history, = [item for item in items if "MEMO-53" in encoded(item)]
        assert history["role"] == "user" and constraint in encoded(history)
        assert encoded(body).count("MEMO-53") == 1

    def grow(provider):
        # A second high reading alone must not charge for another one-pair summary.
        # 批量压缩后再次上报高占用，也不能仅为一轮短对话再次付费。
        _, (next_main,) = run("small-1", observed(provider=provider), provider=provider)
        check_replay(next_main)
        for i in (2, 3):
            run(f"small-{i}", main_answer, provider=provider)

    saved = prepare("openai")
    before = saved.read_bytes()
    # The same measured input fits a large window and triggers compaction on a smaller one.
    # 相同的实际输入在大窗口中可完整保留，在小窗口中则触发压缩。
    run("current-question", observed(tokens=5100), MINT_CONTEXT_TOKENS="32768")
    assert "summary" not in json.loads(saved.read_bytes())
    saved.write_bytes(before)
    _, (narrow, narrow_note) = run("current-question", observed(tokens=5100), memo,
                                    MINT_CONTEXT_TOKENS="8192")
    check_request(narrow, narrow_note)
    assert narrow["max_output_tokens"] <= 2048
    saved.write_bytes(before)
    log, (main, note) = run("current-question", observed(), memo, flags=(*semantic, "--trace"),
                            MINT_RUN_USD="0.05")
    check_request(main, note)
    assert note["prompt_cache_key"] == "mint-summary-v1"
    # The main answer and one summary cost 27,200 regular + 800 cached input and 200 output tokens.
    # 主回答与一次摘要合计 27,200 个普通输入、800 个缓存输入和 200 个输出 token。
    for value in ("Requests 2/", "Input 28000/", "Cached 800", "Output 200/", "$0.027680",
                  "Summary (included)", "Summaries (included)", "Remaining $0.022320"):
        assert value in log, log
    after = saved.read_bytes()
    data = json.loads(after)
    assert data["version"] == 1 and data["revision"] == 11
    assert data["exchanges"] == [{"question": "current-question", "answer": main_answer}]
    assert constraint in encoded(data["summary"]["entries"])
    assert data["summary"]["semantic"] == {"text": memo, "through": 10}
    assert "private-tool-result" not in encoded(data) and "private-project-rule" not in encoded(data)

    # Give local evidence priority when a large memo would crowd out complete recent exchanges.
    # 较长的模型摘要可能挤占最近完整问答的空间，优先保留本地原文。
    large = json.loads(after)
    large["summary"]["semantic"]["text"] = "MISSING-NOTE-" + "x" * 2000
    saved.write_text(encoded(large), encoding="utf-8")
    _, (full,) = run("measure", (400, {}), expected=None)
    assert "MISSING-NOTE-" in encoded(full)
    short_limit = len(encoded(full).encode()) + 256 - 1
    _, (projected,) = run("measure", (400, {}), expected=None, MINT_TURN_INPUT_TOKENS=str(short_limit))
    assert constraint in encoded(projected) and "MISSING-NOTE-" not in encoded(projected)
    assert full["input"][1:] == projected["input"][1:]
    saved.write_bytes(after)

    # Each probe starts with the same saved archive so failures cannot hide a stale memo.
    # 每次探测从相同存档开始，防止失败时使用过时摘要却未被发现。
    grow("openai")
    ready = saved.read_bytes()
    assert len(json.loads(ready)["exchanges"]) == 4
    # Repeated compression must keep absolute exchange IDs even for heavily escaped content.
    # 高转义开销的文本再次压缩后也必须保留原始轮次编号。
    escaped = json.loads(ready)
    escaped["exchanges"][0]["question"] = "Decision: keep the prior change.\n" + '"\\' * 1400
    saved.write_text(encoded(escaped), encoding="utf-8")
    _, (_, escaped_note) = run("escaped", observed(), updated, MINT_SUMMARY_USD="0.04")
    batch = encoded(escaped_note).split("Selected excerpts from this batch")[-1]
    assert "#11 User" in batch and "#1 User" not in batch and len(encoded(escaped_note).encode()) + 256 <= 16384
    saved.write_bytes(ready)
    _, (next_main, next_note) = run("advance-968", observed(), updated)
    check_replay(next_main)
    assert "MEMO-53" in encoded(next_note) and "current-question" in encoded(next_note)
    assert "small-3" in encoded(next_note) and "advance-968" not in encoded(next_note)
    assert json.loads(saved.read_bytes())["summary"]["semantic"] == {"text": updated, "through": 14}
    for flags in ((), ("--summary", "local")):
        saved.write_bytes(after)
        _, (local,) = run("local-only", main_answer, flags=flags)
        assert constraint in encoded(local) and "MEMO-53" not in encoded(local)

    saved.write_bytes(after)
    run("failed-question", (500, {}), expected=None)
    assert saved.read_bytes() == after
    refusal = completed({"type": "message", "role": "assistant",
                         "content": [{"type": "refusal", "refusal": "private-refusal"}]})
    for invalid in (refusal, completed(CALL), " ", "unsafe\x1b[2J", "x" * 2049,
                    (503, {"error": {"message": "private-error"}})):
        saved.write_bytes(ready)
        log, (next_main, recovery_note) = run("recover", observed(), invalid, MINT_RUN_USD="0.05")
        check_replay(next_main)
        archive = json.loads(saved.read_bytes())
        assert archive["summary"]["semantic"] == data["summary"]["semantic"]
        assert archive["summary"]["exchanges"] == 14 and archive["exchanges"][-1]["answer"] == main_answer
        assert "Requests 2/" in log and "Summary (included)" in log
        if isinstance(invalid, tuple) and invalid[0] == 503:
            raw = encoded(recovery_note).encode()
            ascii_bytes = sum(1 for b in raw if b < 128)
            held = (ascii_bytes + 2) // 3 + (len(raw) - ascii_bytes) + 256 + 2 * recovery_note["max_output_tokens"]
            assert "unconfirmed" in log and f"Reserved ${held / 1e6:.6f}" in log, log
        else:
            assert "$0.027680" in log

    # A smaller summary cap shrinks its output without changing the primary request.
    # 限制摘要单次费用时，只缩小摘要输出，不改变主请求。
    saved.write_bytes(before)
    raw_note = encoded(note).encode()
    note_ascii = sum(1 for b in raw_note if b < 128)
    cap = ((note_ascii + 2) // 3 + (len(raw_note) - note_ascii) + 256 + 2 * 256) / 1e6
    _, (unchanged, limited) = run("current-question", observed(), memo, MINT_SUMMARY_USD=f"{cap:.6f}")
    assert unchanged == main and limited["max_output_tokens"] == 256

    # Use the last available step, token, or cent on the answer, never on the optional memo.
    # 优先把剩余的请求次数、token 或费用留给回答，不让可选摘要抢占。
    for settings in ({"MINT_MAX_STEPS": "1"}, {"MINT_SUMMARY_USD": "0"},
                     {"MINT_TURN_OUTPUT_TOKENS": "100"}, {"MINT_TURN_INPUT_TOKENS": "27000"},
                     {"MINT_TURN_USD": "0.101008"}, {"MINT_RUN_USD": "0.101008"}):
        saved.write_bytes(before)
        if "MINT_TURN_USD" in settings or "MINT_RUN_USD" in settings:
            settings.update(MINT_PRICE_PER_MTOK="0.01,0.005,1000", MINT_SUMMARY_USD="1")
        log, _ = run("limited", observed(), **settings)
        summary = json.loads(saved.read_bytes())["summary"]
        assert constraint in encoded(summary["entries"]) and "semantic" not in summary
        assert "Requests 1/" in log and "skipped" in log, log

    # Later tool traffic and child usage count for billing, but cannot retire the parent's history.
    # 工具回放和子代理用量会计入费用，但不能触发主会话的持久化压缩。
    saved.write_bytes(before)
    delegate = call("job", "delegate_task", task="read the note")
    log, _ = run("delegate", completed(delegate), observed(completed(CALL)), "report", observed(),
                 flags=(*semantic, "--delegate"))
    assert "Requests 4/8" in log and "summary" not in json.loads(saved.read_bytes())

    # A delegated investigation consumes the same step allowance as the parent.
    # 子代理调查和主代理共用请求次数上限。
    saved.write_bytes(before)
    log, _ = run("delegate", observed(completed(delegate)), completed(CALL), "report", main_answer,
                 flags=(*semantic, "--delegate"), MINT_MAX_STEPS="4")
    assert "Requests 4/4" in log and "skipped" in log and "semantic" not in json.loads(saved.read_bytes())["summary"]

    for bad in ("", "-1", "nan", "0.0000000001", "1001"):
        log, _ = run("bad configuration", expected=None, MINT_SUMMARY_USD=bad)
        assert "MINT_SUMMARY_USD" in log

    for provider in ("openai-compatible", "anthropic"):
        path = prepare(provider)
        # Cached inputs must count toward the window, even when billed at a discount.
        # 即使缓存输入享受计费折扣，也应完整计入窗口占用。
        summary_reply = memo
        if provider == "anthropic":
            status, message = reply({"type": "text", "text": memo})
            summary_reply = status, dict(message, usage={"input_tokens": 300, "output_tokens": 80})
        log, (main, note) = run("current-question", observed(provider=provider, tokens=23100), summary_reply,
                                provider=provider)
        if provider == "anthropic":
            assert "cache_control" not in note and "unconfirmed" not in log and "Reserved $" not in log, log
        check_request(main, note)
        assert json.loads(path.read_bytes())["summary"]["semantic"]["text"] == memo
        grow(provider)
        last = updated
        if provider == "anthropic":
            last = reply({"type": "text", "text": "private-refusal"}, stop="refusal")
            last[1]["usage"] = dict(input_tokens=300, output_tokens=80, cache_read_input_tokens=None,
                                    cache_creation_input_tokens=None, cache_creation=None)
        log, (body, _) = run("again", observed(provider=provider), last, provider=provider)
        if provider == "anthropic":
            assert "unconfirmed" not in log and "Reserved $" not in log, log
            assert "Removed 0 bytes" in log, log
        check_replay(body)
        expected = memo if provider == "anthropic" else updated
        assert json.loads(path.read_bytes())["summary"]["semantic"]["text"] == expected


if __name__ == "__main__":
    run_scripted(test_semantic_summary)
