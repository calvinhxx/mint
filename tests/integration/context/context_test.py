"""Check request compaction against a loopback model and an isolated session store.
使用本地回环模型和独立的会话存储验证请求上下文压缩。
"""

import json

from .fixtures import encoded
from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import (KEY, MESSAGE, REASONING, answer, call, check_cached_prefix,
                               check_replay, check_request, completed)


def test_context(mint, root, server):
    def size(body):
        return len(encoded(body).encode())

    env = responses_env(root, server, MINT_HOME=str(root / "state"))

    def run(*replies, args=("inspect",), fail=False, **settings):
        result = run_cli(mint, root, server, *args, env=env, replies=replies, extra_env=settings)
        assert (result.returncode != 0) == fail, result.stderr
        assert KEY not in result.stderr and "hidden-middle" not in result.stderr
        if "MINT_TURN_USD" not in settings:
            for request in server.calls:
                check_request(*request)
        check_cached_prefix(server.calls)
        return result.stderr, [body["input"] for _, _, body in server.calls]

    for invalid in ("0", "4095", "abc", "16777217"):
        error, _ = run(fail=True, MINT_CONTEXT_BYTES=invalid)
        assert "MINT_CONTEXT_BYTES" in error

    # The 256-byte cut points fall inside multibyte characters at both ends.
    # 头尾各保留 256 字节时，两个切点均落在多字节字符内部。
    alpha = '开头"\\' + "界" * 1000 + "hidden-middle" + "🌱" * 750 + "结尾"
    beta = "b" * 6100
    (root / "a.txt").write_text(alpha, encoding="utf-8")
    (root / "b.txt").write_text(beta, encoding="utf-8")
    full_a, full_b = f"1: {alpha}\n", f"1: {beta}\n"
    first = [REASONING, call("a", "read_file", path="a.txt")]
    second = [dict(REASONING, id="rs_2", encrypted_content="opaque2"), call("b", "read_file", path="b.txt")]
    again = call("again", "read_file", path="a.txt", limit=None, offset=None)
    a, b, end = completed(*first), completed(*second), completed(MESSAGE)

    # With enough space every prior input remains an exact prefix.
    # 空间充足时，前一份输入始终是下一份输入的完整前缀。
    _, (start, one, both) = run(a, b, end)
    original_size = size(server.calls[-1][2])
    assert check_replay(start, one, first) == {"a": full_a}
    assert check_replay(one, both, second) == {"b": full_b}

    # Re-reading a shortened result must return its full content under the new ID.
    # 重新读取已压缩的结果时，必须用新调用标识返回完整内容。
    log, (_, full, trimmed, reread) = run(a, b, completed(again), end, MINT_CONTEXT_BYTES="11000")
    assert "Context" in log and full == one
    short = trimmed[len(one) - 1]["output"]
    assert "context compacted" in short and "hidden-middle" not in short
    assert short.startswith(full_a[:80]) and short.endswith(full_a[-60:]) and len(short.encode()) < 800
    projected = one[:-1] + [dict(one[-1], output=short)]
    assert check_replay(projected, trimmed, second) == {"b": full_b}
    short_b = reread[len(trimmed) - 1]["output"]
    assert "context compacted" in short_b
    next_prefix = trimmed[:-1] + [dict(trimmed[-1], output=short_b)]
    assert check_replay(next_prefix, reread, [again]) == {"again": full_a}
    assert "Tool results shortened 2" in log
    assert "Requests 4/8" in log and "Cached 1600 (40.0%)" in log

    # An all-reused batch still needs the full source, even over the soft target.
    # 即使超过软目标，整批复用时仍需保留引用的完整原文。
    _, (_, source, reused) = run(a, completed(again), end, MINT_CONTEXT_BYTES="6000")
    assert source == one
    assert "call_id=a" in check_replay(one, reused, [again])["again"]

    # Hard input limits apply to serialized bytes plus overhead after prior usage.
    # 硬性输入限制按序列化字节、额外开销和此前用量共同计算。
    log, (_, _, limited) = run(a, b, end, MINT_TURN_INPUT_TOKENS="14000")
    assert limited == trimmed
    actual = size(server.calls[-1][2])
    assert actual + 256 + 2000 <= 14000
    assert f"Context {actual} bytes  Removed {original_size - actual} bytes" in log
    error, _ = run(a, fail=True, MINT_TURN_INPUT_TOKENS="6000")
    assert "input budget" in error and "Requests 1/" in error

    # Monetary headroom alone can require compaction. Never pre-credit the next cache hit.
    # 仅金额余量不足也会触发压缩。不得预先抵扣下次请求的缓存费用。
    log, (_, _, by_cost) = run(a, b, end, MINT_TURN_USD="0.012")
    assert by_cost == trimmed and "Requests 3/8" in log
    raw = json.dumps(server.calls[-1][2], ensure_ascii=False, separators=(",", ":")).encode()
    ascii_bytes = sum(1 for b in raw if b < 128)
    est = (ascii_bytes + 2) // 3 + (len(raw) - ascii_bytes) + 256
    cap = (12000000 - 2 * 930000 - est * 750) // 4500
    assert server.calls[-1][2]["max_output_tokens"] == cap
    assert 100 <= cap < 4096

    # Omit only complete exchanges. A later request can still recover the original history.
    # 仅从请求中省略完整问答对。后续请求仍能恢复原始历史。
    resume = ("--resume", "work")
    run(answer(alpha), args=("--session", "work", "old"))
    run(answer("recent answer"), args=(*resume, "recent"))
    question = '新问题 "保留"'
    log, (small,) = run(end, args=(*resume, question), MINT_CONTEXT_BYTES="6000")
    assert "Context" in log and small[0]["role"] == "user"
    assert "Conversation summary" in small[0]["content"] and "User  old" in small[0]["content"]
    assert "hidden-middle" not in json.dumps(small)
    assert small[1:] == [{"role": "user", "content": "recent"},
                         {"role": "assistant", "content": "recent answer"},
                         {"role": "user", "content": question}]
    _, (restored,) = run(end, args=(*resume, "continue"))
    assert restored[:2] == [{"role": "user", "content": "old"}, {"role": "assistant", "content": alpha}]
    assert restored[2:5] == small[1:]

    # The single summary grows when a second request drops another pair.
    # 第二个请求再次省略问答对时，只扩展原有摘要。
    run(answer(alpha), args=("--session", "staged", "long"))
    run(answer("r" * 3500), args=("--resume", "staged", "medium"))
    log, (initial, reduced) = run(a, end, args=("--resume", "staged", "now"), MINT_CONTEXT_BYTES="11000")
    assert initial[0]["role"] == "user" and initial[1]["content"] == "medium"
    assert "User  long" in initial[0]["content"] and "medium" not in initial[0]["content"]
    assert reduced[0]["role"] == "user" and reduced[1] == {"role": "user", "content": "now"}
    assert reduced[0]["content"].count("User  long") == 1 and "User  medium" in reduced[0]["content"]
    assert json.dumps(reduced).count("Conversation summary") == 1
    assert check_replay(reduced[:2], reduced, first) == {"a": full_a}
    assert "Exchanges omitted 2" in log

    # Exercise the default target with six different large reads and no summary request.
    # 连续读取六份大文件，验证默认目标生效，且不会多发摘要请求。
    pages = []
    for i in range(6):
        name = f"page-{i}.txt"
        (root / name).write_text(str(i) * 12000, encoding="utf-8")
        pages.append(completed(call(f"page{i}", "read_file", path=name)))
    _, untrimmed = run(*pages, end, MINT_CONTEXT_BYTES="100000")
    before = size(server.calls[-1][2])
    log, automatic = run(*pages, end)
    after = size(server.calls[-1][2])
    assert after <= 65536 < before and automatic[:-1] == untrimmed[:-1]
    assert automatic[-1][-1] == untrimmed[-1][-1] and "Requests 7/8" in log
    assert f"Removed {before - after} bytes" in log
    print(f"Six reads, final request bytes: {before} -> {after}")


if __name__ == "__main__":
    run_scripted(test_context)
