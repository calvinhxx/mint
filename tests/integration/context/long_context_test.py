"""Check rolling and request-only conversation summaries against local providers.
通过本地服务检查滚动会话摘要和仅用于当前请求的摘要。
"""

import json

from .fixtures import context_env, encoded, scripted_replies
from support.cli import run_cli
from support.loopback import run_scripted
from support.messages import replay, reply, tool
from support.responses import CALL, KEY, REASONING, USAGE, answer, call, check_replay, completed


def check_summary(body, *markers):
    messages = body.get("input", body.get("messages"))
    summary, = [item for item in messages if "Conversation summary" in encoded(item.get("content"))]
    assert summary["role"] == "user", summary
    for marker in markers:
        assert encoded(summary["content"]).count(marker) == encoded(body).count(marker) == 1, marker
    return messages[messages.index(summary) + 1:]


def test_long_context(mint, root, server):
    project = root / "project"
    project.mkdir()
    store = root / "state"
    rules = project / "AGENTS.md"
    (project / "note.txt").write_text("private-tool-body", encoding="utf-8")
    env = context_env(root, server, MINT_HOME=str(store))

    def run(name, question, *replies, provider="openai", flags=(), fail=False, **settings):
        messages = provider == "anthropic"
        rate = "0,0,0" if provider == "openai-compatible" else "1,0.1,2"
        result = run_cli(mint, project, server, "--provider", provider, "--session", name, *flags, question,
                         env={**env, "MINT_PRICE_PER_MTOK": rate, **settings},
                         replies=scripted_replies(replies, messages))
        assert (result.returncode != 0) == fail, result.stderr
        assert all(path == ("/v1/messages" if messages else "/v1/responses") for path, _, _ in server.calls)
        assert KEY not in result.stderr + result.stdout
        assert "NORTH-73" not in result.stderr and "MOSS-42" not in result.stderr
        return [body for _, _, body in server.calls]

    filler = "普通记录，供以后查阅。\n" * 220
    long_answer = filler + "必须保留接口 BLUE-918 的兼容性。\n" + filler

    # Small exchanges survive well past six turns, even with project rules and a tool call.
    # 即使包含项目规则和工具调用，短问答也应能完整保留超过六轮。
    rules.write_text("private-old-rule", encoding="utf-8")
    run("rolling", r'Constraint: retain project code "NORTH-73" in src\code.', completed(REASONING, CALL),
        "Decision: use team MOSS-42.")
    rules.unlink()
    for i in range(1, 10):
        body, = run("rolling", f"question-{i}", f"answer-{i}")
        assert "Conversation summary" not in encoded(body["input"])
        assert len(body["input"]) == 2 * i + 1
    saved, = (store / "sessions").rglob("*.json")
    retained = json.loads(saved.read_bytes())
    assert "summary" not in retained and len(retained["exchanges"]) == 10

    # A high confirmed prompt count retires a batch. Keep the current answer intact for later replay.
    # 已确认的高输入用量触发批量压缩。当前回答须完整保留供后续回放。
    usage = dict(USAGE, input_tokens=27000, total_tokens=27100)
    run("rolling", "latest-question", (200, dict(answer(long_answer)[1], usage=usage)))
    snapshot = saved.read_bytes()
    data = json.loads(snapshot)
    assert data["exchanges"] == [{"question": "latest-question", "answer": long_answer}]
    assert data["summary"]["exchanges"] == 10
    for marker in ("NORTH-73", "MOSS-42"):
        assert marker in encoded(data["summary"]) and marker not in encoded(data["exchanges"])
    for private in ("private-old-rule", "private-tool-body", "opaque", KEY):
        assert private not in encoded(data)

    # A failed turn cannot rotate the window. Only the parent receives its conversation history.
    # 失败的提问不能滚动历史窗口，只有主代理接收自身的历史会话。
    run("rolling", "failed-step", (400, {}), fail=True)
    assert saved.read_bytes() == snapshot
    task = call("job", "delegate_task", task="inspect the note")
    rules.write_text("current-project-guidance", encoding="utf-8")
    parent, child, final = run("rolling", "current-question", completed(task), "worker-report", "done",
                               flags=("--delegate", "--trace"))
    rules.unlink()
    for body in (parent, final):
        tail = check_summary(body, "NORTH-73", "MOSS-42")
        assert "latest-question" in encoded(tail[0]) and "current-question" in encoded(tail[2])
        assert encoded(body).count("current-project-guidance") == 1
        for private in ("private-old-rule", "private-tool-body", "opaque", "failed-step"):
            assert private not in encoded(body)
    assert check_replay(parent["input"], final["input"], [task]) == {"job": "worker-report"}
    separate, = run("separate", "fresh", "ok")
    for body in (child, separate):
        for marker in ("Conversation summary", "NORTH-73", "MOSS-42", "latest-question", "BLUE-918"):
            assert marker not in encoded(body["input"])

    # The stored summary and a newly omitted exchange must coexist without duplicate excerpts.
    # 持久化的摘要和本次新省略的问答应同时可见，且不能产生重复摘录。
    combined, = run("rolling", "compact", "done", MINT_CONTEXT_BYTES="8000")
    assert len(encoded(combined).encode()) <= 8000
    check_summary(combined, "NORTH-73", "MOSS-42", "BLUE-918")
    assert json.loads(saved.read_bytes())["summary"] == data["summary"]

    # Failed probes keep history fixed while testing the exact serialized cost, including escapes.
    # 用失败响应固定历史，检查包含转义字符在内的精确序列化开销。
    full, = run("rolling", "measure", (400, {}), fail=True)
    recent = check_summary(full, "NORTH-73", "MOSS-42")
    assert recent[1] == {"role": "assistant", "content": long_answer}
    limit = len(encoded(full).encode()) + 256
    exact, = run("rolling", "measure", (400, {}), fail=True, MINT_TURN_INPUT_TOKENS=str(limit))
    assert exact == full
    for budget in (limit - 1, len(encoded(dict(full, input=recent)).encode()) + 256):
        smaller, = run("rolling", "measure", (400, {}), fail=True, MINT_TURN_INPUT_TOKENS=str(budget))
        assert len(encoded(smaller).encode()) + 256 <= budget
        assert smaller["input"][-len(recent):] == recent
    assert "Conversation summary" not in encoded(smaller["input"])

    # A short pair costs less than the fallback omission notice. Neither may block the question.
    # 极短问答比省略提示更短，两者都不能占用当前问题所需的预算。
    minimal, = run("empty", "alone", (400, {}), fail=True)
    run("tiny", "q", "a")
    only, = run("tiny", "alone", "ok", MINT_TURN_INPUT_TOKENS=str(len(encoded(minimal).encode()) + 256))
    assert only == minimal

    # Fit a pinned prompt by reducing provisional output space. An impossible prompt stays local.
    # 受保护提示可占用部分预留输出空间，完全放不下时不能发出请求。
    text = "x" * (9900 - len(encoded(minimal).encode()) + len("alone"))
    large, = run("pinned", text, "ok", MINT_CONTEXT_TOKENS="4096")
    assert 16 <= large["max_output_tokens"] < 1024
    assert (len(encoded(large).encode()) + 2) // 3 + large["max_output_tokens"] <= 4096
    run("impossible", "x" * 16000, fail=True, MINT_CONTEXT_TOKENS="4096")

    # A reservation in bytes is not confirmed token usage. Missing usage uses the local estimate.
    # 不能把字节预留当成实际 token 用量，服务未上报时改用本地估算。
    no_usage = answer("ok")[1]
    no_usage.pop("usage")
    run("estimate", "keep-this", "first")
    run("estimate", "small", (200, no_usage), MINT_CONTEXT_TOKENS="4096")
    retained, = run("estimate", "third", "ok")
    assert retained["input"][0]["content"] == "keep-this"
    run("estimate", "x" * 5500, (200, no_usage), MINT_CONTEXT_TOKENS="4096")
    compressed, = run("estimate", "final", "ok")
    check_summary(compressed, "keep-this")

    # A byte limit may hide a recent pair temporarily. Its important middle line must survive.
    # 字节上限可能临时隐藏最近的问答对，但正文中段的关键约束应保留。
    for provider in ("openai", "openai-compatible", "anthropic"):
        name = "limit-" + provider
        messages = provider == "anthropic"
        field = "messages" if messages else "input"
        run(name, "investigate", long_answer, provider=provider)
        run(name, "recent", "recent-result", provider=provider)
        read = tool("read", "read_file", path="note.txt")
        action = reply(read, stop="tool_use") if messages else completed(CALL)
        initial, followup = run(name, "what next?", action, "ok", provider=provider, MINT_CONTEXT_BYTES="8000")
        for body in (initial, followup):
            assert len(encoded(body).encode()) <= 8000
            tail = check_summary(body, "BLUE-918")
            if messages:
                assert body[field][0]["content"].endswith("\n\nrecent")
                assert all(item["role"] == ("assistant" if i % 2 else "user")
                           for i, item in enumerate(body[field]))
            else:
                assert tail[0] == {"role": "user", "content": "recent"}
                tail = tail[1:]
            assert tail[:2] == [{"role": "assistant", "content": "recent-result"},
                                {"role": "user", "content": "what next?"}]
        if messages:
            assert followup[field][:-2] == initial[field]
            assert replay(followup[field], [read])[0]["content"] == "1: private-tool-body\n"
        else:
            assert check_replay(initial[field], followup[field], [CALL]) == {"call_1": "1: private-tool-body\n"}
        restored, = run(name, "continue", "ok", provider=provider)
        assert restored[field][1] == {"role": "assistant", "content": long_answer}
        assert "Conversation summary" not in encoded(restored[field])


if __name__ == "__main__":
    run_scripted(test_long_context)
