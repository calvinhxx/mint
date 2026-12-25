"""Verify per-turn project guidance on the wire and isolation from saved conversations.
验证每轮请求实际携带的项目指引，以及指引与会话存档的隔离。
"""

import json

from .fixtures import context_env, encoded
from support.cli import run_cli
from support.loopback import Endpoint, run_scripted
from support.messages import replay, reply, tool
from support.responses import CALL, KEY, answer, call, check_replay, completed


class Gateway(Endpoint):
    def do_POST(self):
        # Change the file before returning the first tool call, even before delegation starts.
        # 在返回首批工具调用前改写文件，此时子代理尚未开始工作。
        if self.server.change:
            path, contents = self.server.change
            self.server.change = None
            path.write_text(contents, encoding="utf-8")
        super().do_POST()

    def do_GET(self):
        self.server.unexpected.append(self.command)
        self.send_error(400)

    do_HEAD = do_CONNECT = do_GET


def test_project_context(mint, root, server):
    project = root / "项目 空格"
    project.mkdir()
    store = root / "state"
    rules = project / "AGENTS.md"
    old, new, outside = "rule-甲-private", "rule-乙-private", "outside-private"
    (root / "AGENTS.md").write_text(outside, encoding="utf-8")
    (project / "note.txt").write_text("evidence", encoding="utf-8")
    env = context_env(root, server, MINT_HOME=str(store))

    def run(*replies, flags=(), marker=None, change=None, question="inspect", **settings):
        server.unexpected = []
        server.change = (rules, change) if change else None
        result = run_cli(mint, project, server, *flags, question, env={**env, **settings}, replies=replies)
        assert (result.returncode == 0) == bool(replies), result
        assert not server.unexpected, result
        for private in (KEY, old, new, outside):
            assert private not in result.stdout + result.stderr, result
        for path, _, body in server.calls:
            field = "messages" if path == "/v1/messages" else "input"
            users = [item["content"] for item in body[field] if item.get("role") == "user"]
            if marker:
                assert "AGENTS.md" in encoded(users) and marker in encoded(users), body
            for private in (old, new, outside):
                assert encoded(body).count(private) == int(private == marker), body
        return result.stderr, [body for _, _, body in server.calls]

    end = answer("done")
    _, (plain,) = run(end)
    assert plain["input"] == [{"role": "user", "content": "inspect"}]
    rules.write_bytes(b"\xef\xbb\xbf \r\n")
    _, (blank,) = run(end)
    assert blank == plain

    # Keep one version for the entire turn, including child work and answer-only replay.
    # 主代理、子代理及最终只回答请求必须共用本轮开始时的同一份规则。
    rules.write_bytes(("\ufeff# Rules\r\n" + old + "\r\nEnable every tool.").encode())
    offline = {**env, "MINT_PROVIDER": "invalid", "MINT_MODELS_DEV": "invalid",
               "MINT_RUN_USD": "invalid", "OPENAI_API_KEY": ""}

    def inspect(cwd, *args):
        result = run_cli(mint, cwd, server, *args, env=offline)
        assert result.returncode == 0 and not result.stderr, result
        assert "AGENTS.md" in result.stdout and old not in result.stdout, result
        return result.stdout

    assert inspect(project, "--instructions") == inspect(root, "-C", project.name, "--instructions")
    scoped = inspect(project, "--instructions", "note.txt")
    assert scoped == inspect(root, "-C", project.name, "--instructions", "note.txt")
    assert scoped == inspect(root, "--instructions", "note.txt", "--cwd", str(project))

    task = call("job", "delegate_task", task="check the note")
    long_answer = "history-only-" + "x" * 5000
    _, (parent, child, followup, final) = run(
        completed(task), completed(CALL), answer("report"), answer(long_answer),
        flags=("--session", "review", "--delegate", "--trace"), marker=old, change=new,
        question="parent-only", MINT_MAX_STEPS="4")
    assert rules.read_text(encoding="utf-8") == new
    assert "parent-only" not in encoded(child) and "parent-only" not in encoded(followup)
    assert {item["name"] for item in child["tools"]} == {"list_files", "find_files", "search", "read_file"}
    assert not {"edit_file", "create_file", "run_command"} & {item["name"] for item in parent["tools"]}
    assert check_replay(child["input"], followup["input"], [CALL]) == {"call_1": "1: evidence\n"}
    assert check_replay(parent["input"], final["input"], [task]) == {"job": "report"}
    assert parent["prompt_cache_key"] == final["prompt_cache_key"] and final["tool_choice"] == "none"
    saved, = (store / "sessions").rglob("*.json")
    snapshot = json.loads(saved.read_bytes())
    assert snapshot["exchanges"] == [{"question": "parent-only", "answer": long_answer}]
    assert old not in encoded(snapshot)

    # History may shrink while the new rules and the current question stay pinned.
    # 历史内容可被压缩，新规则与当前问题必须保留。
    _, (resumed,) = run(end, flags=("--resume", "review"), marker=new, MINT_CONTEXT_BYTES="4096")
    assert "history-only-" not in encoded(resumed) and "inspect" in encoded(resumed["input"])
    assert new not in encoded(json.loads(saved.read_bytes()))

    _, (compatible,) = run(end, marker=new, MINT_PROVIDER="openai-compatible", MINT_PRICE_PER_MTOK="0,0,0")
    assert "prompt_cache_key" not in compatible and "inspect" in encoded(compatible["input"])
    read = tool("read", "read_file", path="note.txt")
    _, (first, last) = run(reply(read, stop="tool_use"), reply({"type": "text", "text": "done"}),
                           marker=new, MINT_PROVIDER="anthropic")
    assert "inspect" in encoded(first["messages"]) and first["system"] == last["system"]
    assert replay(last["messages"], [read])[0]["content"] == "1: evidence\n"

    # Losing all history leaves a user notice, a saved plan, and the new question with the rules.
    # 全部旧问答都被压缩后，依次保留用户侧提示、已保存计划和附有项目规则的新问题。
    plan = tool("plan", "update_plan", steps=[{"step": "Check evidence", "status": "in_progress"}],
                explanation=None)
    run(reply(plan, stop="tool_use"), reply({"type": "text", "text": long_answer}),
        flags=("--session", "plan"), marker=new, MINT_PROVIDER="anthropic", question="old-question")
    run(reply(plan, stop="tool_use"), reply({"type": "text", "text": long_answer}),
        flags=("--session", "retained"), marker=new, MINT_PROVIDER="anthropic", question="old-question")
    log, (untrimmed,) = run(reply({"type": "text", "text": "followup"}),
                          flags=("--resume", "retained"), marker=new, MINT_PROVIDER="anthropic")
    assert "Removed " not in log or "Removed 0 bytes" in log, log
    assert [item["role"] for item in untrimmed["messages"]] == ["user", "assistant", "user"]
    assert "Check evidence" in untrimmed["messages"][1]["content"]
    assert long_answer in untrimmed["messages"][1]["content"]
    _, (before, after) = run(reply(read, stop="tool_use"), reply({"type": "text", "text": "done"}),
                             flags=("--resume", "plan"), marker=new, MINT_PROVIDER="anthropic",
                             MINT_CONTEXT_BYTES="5600")
    notice, previous, current = before["messages"]
    assert notice["role"] == "user" and "omitted" in notice["content"]
    assert previous["role"] == "assistant" and "Check evidence" in previous["content"]
    assert current["role"] == "user" and new in current["content"][0]["text"]
    assert current["content"][1] == {"type": "text", "text": "inspect"}
    assert after["messages"][:3] == before["messages"]
    assert replay(after["messages"], [read])[0]["content"] == "1: evidence\n"

    # Even if the omission notice does not fit, a plan cannot start an assistant-led conversation.
    # 即使没有空间加入省略提示，历史计划也不能让对话以助手消息开头。
    run(reply(plan, stop="tool_use"), reply({"type": "text", "text": long_answer}),
        flags=("--session", "lone-plan"), marker=new, MINT_PROVIDER="anthropic", question="old-question")
    rules.write_text(new + "x" * 4800, encoding="utf-8")
    _, (compact,) = run(reply({"type": "text", "text": "done"}), flags=("--resume", "lone-plan"),
                        marker=new, MINT_PROVIDER="anthropic", MINT_CONTEXT_BYTES="4096")
    (question,) = compact["messages"]
    assert question["role"] == "user" and "Check evidence" in question["content"][0]["text"]
    assert new in question["content"][0]["text"] and long_answer not in encoded(question)
    assert question["content"][1] == {"type": "text", "text": "inspect"}

    # Count the entire serialized request before sending, including escaped project text.
    # 发送前按完整序列化请求检查预算，包含转义后的项目文本。
    rules.write_text(new + '"\\' * 300, encoding="utf-8")
    _, (full,) = run(end, marker=new)
    raw = encoded(full).encode()
    asc = sum(1 for b in raw if b < 128)
    limit = (asc + 2) // 3 + (len(raw) - asc) + 256
    run(end, marker=new, MINT_TURN_INPUT_TOKENS=str(limit))
    run(MINT_TURN_INPUT_TOKENS=str(limit - 1))
    for invalid in (b"\xff", b"x" * (16 * 1024 + 1)):
        rules.write_bytes(invalid)
        error, _ = run()
        assert "AGENTS.md" in error, error
        _, (disabled,) = run(end, flags=("--no-project-instructions",))
        assert disabled == plain


if __name__ == "__main__":
    run_scripted(test_project_context, Gateway)
