"""Check native Messages and Responses delegation against two loopback providers.
用两个本地回环服务验证原生 Messages 与 Responses 的双向委派。
"""

import subprocess

from support.cli import isolated_env
from support.loopback import HeaderEndpoint, run_scripted
from support.messages import mixed_reply
from support.responses import CALL, KEY, MESSAGE, REASONING, answer, call, check_replay, completed


def test_mixed(mint, root, responses, messages):
    host = f"http://127.0.0.1:{responses.server_port}"
    claude = f"http://127.0.0.1:{messages.server_port}"
    env = isolated_env(root, MINT_HOME=str(root / "state"), OPENAI_BASE_URL=host + "/v1",
                       OPENAI_API_KEY=KEY, OPENAI_MODEL="oai-test", ANTHROPIC_BASE_URL=claude,
                       ANTHROPIC_API_KEY="mock-claude-key", ANTHROPIC_MODEL="claude-test",
                       MINT_PRICE_PER_MTOK="2,0.5,4,2.5", MINT_SUBAGENT_PRICE_PER_MTOK="1,0.1,3,1.25")
    (root / "note.txt").write_text("private-evidence", encoding="utf-8")
    private = (KEY, env["ANTHROPIC_API_KEY"], "worker-key", "claude-signature", "oai-opaque",
               "child-report", "private-evidence", "private-error")

    def run(flags, oai=(), ant=(), *, fail=False, **settings):
        for server, replies in ((responses, oai), (messages, ant)):
            server.calls, server.headers, server.replies = [], [], list(replies)
        config = {k: v for k, v in {**env, **settings}.items() if v is not None}
        result = subprocess.run([mint, *flags, "parent-question"], cwd=root, env=config,
                                capture_output=True, input="", encoding="utf-8", timeout=10)
        assert (result.returncode != 0) == fail, result.stderr
        assert result.stdout == ("" if fail else "found it\n"), result.stdout
        assert all(secret not in result.stderr for secret in private)
        for server, replies in ((responses, oai), (messages, ant)):
            assert len(server.calls) == len(replies) and not server.replies, result.stderr
        return result.stderr

    def routes(oai_parent):
        for server, token in ((responses, "claude-signature"), (messages, "oai-opaque")):
            for (path, auth, body), headers in zip(server.calls, server.headers):
                assert all(value not in str(body) for value in (*private[:3], token))
                if server is responses:
                    assert path == "/v1/responses" and auth == f"Bearer {KEY}"
                    assert "x-api-key" not in headers and "anthropic-version" not in headers
                    assert body["model"] == "oai-test" and "messages" not in body
                else:
                    assert path == "/v1/messages" and auth is None
                    assert headers["x-api-key"] == env["ANTHROPIC_API_KEY"]
                    assert headers["anthropic-version"] == "2023-06-01"
                    assert body["model"] == "claude-test" and "input" not in body
                if (server is responses) != oai_parent:
                    assert "parent-question" not in str(body)
                    assert {t["name"] for t in body["tools"]} == {"read_file", "find_files", "search", "list_files"}
                else:
                    assert "private-evidence" not in str(body)
                    assert "delegate_task" in {t["name"] for t in body["tools"]}

    # Both protocols reuse the same call ID. Only the report crosses the provider boundary.
    # 两种协议复用同一调用标识，只有最终报告能跨服务传递。
    flags = ("--delegate", "--subagent-provider", "anthropic")
    reverse = {"MINT_PROVIDER": "anthropic", "MINT_SUBAGENT_PROVIDER": "openai"}
    # No Responses write detail, so all 600 uncached tokens use the higher write rate.
    # Responses 未提供写入明细，因此 600 个未命中 token 全部按较高的写入费率估算。
    for oai_parent, cost in ((True, "$0.005390"), (False, "$0.004480")):
        task, read = ("delegate_task", {"task": "inspect note"}), ("read_file", {"path": "note.txt"})
        (name, args), (native, params) = (task, read) if oai_parent else (read, task)
        oa = [dict(REASONING, encrypted_content="oai-opaque"), call(CALL["call_id"], name, **args)]
        an = [{"type": "thinking", "thinking": "hidden", "signature": "claude-signature"},
              {"type": "tool_use", "id": CALL["call_id"], "name": native, "input": params}]
        oai = [completed(*oa), completed(MESSAGE) if oai_parent else answer("child-report")]
        ant = [mixed_reply(*an), mixed_reply({"type": "text", "text": "child-report" if oai_parent else "found it"})]
        log = run(flags if oai_parent else ("--delegate",), oai, ant, **({} if oai_parent else reverse))
        routes(oai_parent)
        first, last = [body["input"] for _, _, body in responses.calls]
        initial, final = [body["messages"] for _, _, body in messages.calls]
        report, evidence = "child-report", "1: private-evidence\n"
        assert check_replay(first, last, oa)[CALL["call_id"]] == (report if oai_parent else evidence)
        assert final[:-1] == initial + [{"role": "assistant", "content": an}]
        block, = final[-1]["content"]
        assert final[-1]["role"] == "user" and block["type"] == "tool_result"
        assert block["tool_use_id"] == CALL["call_id"] and block["content"] == (evidence if oai_parent else report)
        for field in ("Requests 4/8", "Input 3200/", "Cached 1200 (37.5%)", "Output 300/", cost):
            assert field in log, log

    # A failed child must not trigger a retry on the parent or inherit the parent's secret.
    # 子代理请求失败时不能改用主代理重试，也不能继承主代理的密钥。
    run(flags, fail=True, ANTHROPIC_API_KEY=None)
    run(flags, fail=True, MINT_SUBAGENT_API_KEY="")
    run(flags, fail=True, ANTHROPIC_BASE_URL=host + "/v1", ANTHROPIC_API_KEY=None)
    run(("--delegate",), fail=True, OPENAI_API_KEY=None, **reverse)
    start = completed(call("job", "delegate_task", task="inspect"))
    child = mixed_reply({"type": "text", "text": "child-report"})
    # One shared output allowance must shrink both protocols' limits in request order.
    # 两种协议按请求顺序消耗同一份输出额度，后续上限必须随余额缩减。
    log = run(flags, [start, completed(MESSAGE)], [child], MINT_TURN_OUTPUT_TOKENS="250")
    assert [body["max_output_tokens"] for _, _, body in responses.calls] == [250, 100]
    assert messages.calls[0][2]["max_tokens"] == 150 and "Output 250/250" in log
    log = run(flags, [start], [child], fail=True, MINT_TURN_OUTPUT_TOKENS="150")
    assert "output budget" in log and "Requests 2/8" in log
    assert messages.calls[0][2]["max_tokens"] == 50
    log = run(flags, [start], fail=True, MINT_SUBAGENT_PRICE_PER_MTOK="100,0,1,125",
              MINT_TURN_USD="0.03")
    assert "cost budget" in log and "Requests 1/8" in log
    log = run(flags, [start], [(401, {"error": "private-error"})], fail=True)
    assert "401" in log and "usage unconfirmed" in log
    routes(True)
    run(flags, fail=True, MINT_SUBAGENT_BASE_URL=claude + "/gateway")
    run(flags, [start, completed(MESSAGE)], [child],
        MINT_SUBAGENT_MODEL="worker", MINT_SUBAGENT_BASE_URL=claude + "/gateway",
        MINT_SUBAGENT_API_KEY="worker-key")
    path, auth, body = messages.calls[0]
    assert path == "/gateway/v1/messages" and auth is None and body["model"] == "worker"
    assert messages.headers[0]["x-api-key"] == "worker-key"

    # The same URL under a different protocol cannot resume a parent snapshot.
    # 相同地址切换协议后不能恢复主代理原有的会话。
    run(("--session", "protocol"), [completed(MESSAGE)], OPENAI_BASE_URL=host)
    run(("--provider", "anthropic", "--resume", "protocol"), fail=True, ANTHROPIC_BASE_URL=host)
    run(("--resume", "protocol"), [completed(MESSAGE)], OPENAI_BASE_URL=host)


if __name__ == "__main__":
    run_scripted(test_mixed, HeaderEndpoint, HeaderEndpoint)
