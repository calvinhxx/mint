"""Check live project instructions against a REPL and a loopback provider.
使用交互终端和回环服务检查项目指令的动态更新。
"""

import json

from support.cli import responses_env
from support.loopback import Endpoint, run_scripted
from support.responses import KEY, answer, call, completed
from support.terminal import read_until, send_line, terminal, terminal_process


class Gateway(Endpoint):
    def do_GET(self):
        self.server.unexpected.append((self.command, self.path))
        self.send_response(400)
        self.end_headers()

    do_HEAD = do_CONNECT = do_GET


def test_instructions(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    # Leave room for the interactive tool schemas and several short exchanges, but never the long answer.
    # 为交互工具定义和几轮短对话预留空间，同时确保超长回答无法放入窗口。
    context_bytes = 8192
    env = responses_env(root, server, TERM="dumb", MINT_MODELS_DEV="off", MINT_CONTEXT_BYTES=str(context_bytes),
                        MINT_PRICE_PER_MTOK="1,0.1,2", HTTPS_PROXY=base, ALL_PROXY=base)
    server.calls, server.replies, server.unexpected = [], [], []
    project = root / "AGENTS.md"
    first, edited, restored = "项目规范-A", "项目规范-B", "项目规范-C"
    markers = (first, edited, restored)
    project.write_text(first, encoding="utf-8")

    with terminal() as (master, slave):
        def send(line, reply=None):
            before = len(server.calls)
            if reply is not None:
                server.replies.append(answer(reply))
            send_line(master, line)
            output = read_until(master)
            assert not server.unexpected and KEY not in output, output
            assert not server.replies and len(server.calls) == before + (reply is not None), (line, output)
            if not line.startswith("/instructions show"):
                assert not any(marker in output for marker in markers), line
            return output

        def ask(question, expected, reply="done"):
            assert reply in send(question, reply)
            path, auth, body = server.calls[-1]
            assert path == "/v1/responses" and auth == "Bearer " + KEY
            users = [item["content"] for item in body["input"] if item.get("role") == "user"]
            content = json.dumps(users, ensure_ascii=False)
            payload = json.dumps(body, ensure_ascii=False, separators=(",", ":"))
            assert question in content
            for marker in markers:
                assert content.count(marker) == payload.count(marker) == (marker == expected), question
            return payload

        with terminal_process([mint], root, env, slave) as process:
            assert first not in read_until(master) and not server.calls and not server.unexpected
            status = send("/instructions")
            assert "AGENTS.md" in status and str(len(first.encode())) in status, status
            assert first in send("/instructions show")
            context = send("/context")
            assert "AGENTS.md" in context and "History 0 exchanges" in context and f"Target {context_bytes} bytes" in context

            # The first answer forces compaction on the next turn. Only the new rules should survive.
            # 首轮回答触发下一轮压缩，压缩后的请求中只能包含新规则。
            long_answer = "old-answer-" + "x" * context_bytes
            ask("first question", first, long_answer)
            project.write_text(edited, encoding="utf-8")
            payload = ask("second question", edited)
            assert "old-answer-" not in payload
            context = send("/context")
            assert f"Context {len(payload.encode())} bytes" in context and "Project" in context, context
            assert "Exchanges omitted 1  Replayed 0" in context and "History 2 exchanges" in context, context
            blocks = json.loads(payload)["input"][-1]["content"]
            wire = len(json.dumps(blocks, ensure_ascii=False, separators=(",", ":")).encode())
            assert f"User context +{wire - len(json.dumps('second question'))} bytes encoded" in context
            assert "old-answer-" in send("/history")
            assert "Trace #" in send("/trace")

            assert "disabled" in send("/instructions off").lower()
            assert "disabled" in send("/context").lower()
            preview = send("/instructions show")
            assert "disabled" in preview and edited in preview
            ask("without rules", None)
            send("/instructions on")
            ask("with rules", edited)
            project.unlink()
            ask("removed", None)

            # A bad file must not silently reuse earlier instructions or charge for a question.
            # 文件异常时不能静默使用旧指令，也不能为本次提问产生费用。
            project.write_bytes(b"broken\x00text")
            assert "AGENTS.md" in send("blocked")
            project.write_text(restored, encoding="utf-8")
            ask("recovered", restored)
            assert "blocked" not in send("/history")

            # A smaller window filters request history without modifying the chat or project guidance.
            # 缩小窗口仅过滤请求中的历史，不改写聊天记录或项目规则。
            send("/new")
            ask("history-first", restored)
            ask("history-second", restored)
            assert "Replay 1 (limit 1)" in send("/context keep 1")
            for invalid in ("4097", "-1", "1x", "9999999999999999999999"):
                assert "0 to 4096" in send("/context keep " + invalid)
            assert "/context keep N" in send("/context keep")
            assert "Replay 1 (limit 1)" in send("/context")
            payload = ask("history-third", restored)
            assert len(payload.encode()) <= context_bytes
            assert "history-first" not in payload and "history-second" in payload
            assert "Exchanges omitted 0  Replayed 1" in send("/context")
            assert "Replay 0 (limit 0)" in send("/context keep   0")
            payload = ask("history-fourth", restored)
            assert "history-third" not in payload and "history-first" in send("/history")
            assert "Replay 4 (limit 4096)" in send("/context keep 4096")
            assert "Replay 4 (auto)" in send("/context reset")
            payload = ask("history-fifth", restored)
            assert "history-first" in payload and "history-fourth" in payload

            # Previewing another path must not switch the next question's scope.
            # 预览其他路径不能切换下一问的初始作用范围。
            nested = root / "nested folder"
            nested.mkdir()
            rules = nested / "AGENTS.md"
            rules.write_text("local-only-1", encoding="utf-8")
            preview = send("/instructions show nested folder")
            assert preview.index(restored) < preview.index("local-only-1")
            assert "local-only-1" not in ask("before-scope", restored)
            status = send("/instructions scope nested folder")
            assert "nested folder/AGENTS.md" in status and "local-only-1" not in status
            assert "does not exist" in send("/instructions scope missing")
            assert "local-only-1" in ask("after-scope", restored)
            rules.write_text("local-only-2", encoding="utf-8")
            payload = ask("updated-child", restored)
            assert "local-only-2" in payload and "local-only-1" not in payload
            send("/instructions scope .")
            last, upcoming = send("/context").split("Next question")
            assert "nested folder/AGENTS.md" in last and "nested folder/AGENTS.md" not in upcoming
            assert "local-only-2" not in ask("back-at-root", restored)
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0

    # Custom commands may request clarification but must not override a built-in or retain the reply in history.
    # 自定义命令可以触发澄清问题，但不能覆盖内置命令或将澄清答复写入历史记录。
    commands = root / ".mint" / "commands"
    commands.mkdir(parents=True, exist_ok=True)
    (commands / "custom.md").write_text("---\ndescription: demo\n---\nTemplate $ARGUMENTS", encoding="utf-8")
    (commands / "help.md").write_text("shadowed command", encoding="utf-8")
    server.calls.clear()
    with terminal() as (master, slave), terminal_process([mint], root, env, slave) as process:
        read_until(master)
        send("/stream off")
        assert "/custom " in send("/commands")
        send("/help")
        assert not server.calls
        server.replies = [completed(call("q", "ask_user", question="Choose a color?", options=[])), answer("Done")]
        send_line(master, "/custom example")
        assert "Choose a color?" in read_until(master, "Answer> ")
        send_line(master, "VIOLET")
        assert "Done" in read_until(master)
        assert len(server.calls) == 2 and not server.replies and not server.unexpected
        assert "Template example" in str(server.calls[0][2]["input"])
        assert "VIOLET" in server.calls[1][2]["input"][-1]["output"]
        assert "VIOLET" not in send("/history")
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0


if __name__ == "__main__":
    run_scripted(test_instructions, Gateway)
