"""Exercise the host's completion check against real, approved commands.
使用真实、经批准的命令测试宿主的任务验收。
"""

import json
import os

from support import gemini
from support.approvals import EDIT, NEW, OLD, approval_process, preview
from support.chat import chat_call, chat_reply
from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.messages import reply, text, tool
from support.responses import answer, call, completed
from support.terminal import read_until, send_line


def test_verification(mint, root, server):
    env = responses_env(root, server, PATH=os.defpath)
    note = root / "note.txt"
    marker = root / "attempts"
    (root / "reason").write_text("check-diagnostic\n")
    check = f'printf x >> attempts; test "$(cat note.txt)" = {NEW} || {{ cat reason; exit 7; }}'

    def ask(replies, choices, *, options=(), command=check, success=False, **settings):
        server.calls, server.replies = [], list(replies)
        argv = [mint, "--shell", "--edit", "--verify", command, *options, "fix the note"]
        log = ""
        with approval_process(argv, root, {**env, **settings}) as (master, process):
            for choice in choices:
                if choice in ("edit", "reject-edit"):
                    log += preview(master)
                    send_line(master, "y" if choice == "edit" else "n")
                else:
                    shown = read_until(master, "Run this command? [run/N] ")
                    assert command in shown and "[verification]" in shown, shown
                    log += shown
                    send_line(master, choice)
            stdout, _ = process.communicate(timeout=8)
            assert process.returncode == (0 if success else 1), (stdout, log)
            assert stdout == (b"verified\n" if success else b""), stdout
        assert len(server.calls) == len(replies) and not server.replies, server.calls
        return log

    for args in (("--verify", "true"), ("--verify", "true", "--shell", "--models")):
        assert run_cli(mint, root, server, *args, env=env).returncode != 0
    ask([], [], command="true\nfalse")
    ask([], [], MINT_MAX_CALLS="0")

    # Schema repair must not consume the one independent check or skip its command.
    # 修复 JSON 格式不能消耗独立的验收机会，也不能跳过验收命令。
    schema = root / "result.schema.json"
    schema.write_text(json.dumps({"type": "object", "properties": {"ok": {"type": "boolean"}},
                                  "required": ["ok"], "additionalProperties": False}))
    fixed = run_cli(mint, root, server, "--json", "--output-schema", str(schema), "--shell",
                    "--permission-mode", "yolo", "--verify", "printf x >> verified-once", "report",
                    env=env, replies=[answer("malformed"), answer('{"ok":true}')])
    assert fixed.returncode == 0 and (root / "verified-once").read_text() == "x", fixed
    assert json.loads(fixed.stdout.splitlines()[-1])["status"] == "completed"

    # Re-read after the failed check, apply an edit, then re-check before committing the answer.
    # 首次验收失败后重新读取文件并编辑，再次通过检查后才能提交答案。
    note.write_text(OLD + "\n")
    read = call("before", "read_file", path="note.txt")
    begin = call("start", "update_plan", steps=[{"step": "Fix the note", "status": "in_progress"}],
                 explanation=None)
    log = ask([completed(begin, read), answer("premature"), completed(dict(read, call_id="fresh"), EDIT),
               answer("verified")], ["run", "edit", "run"], options=("--session", "fix"), success=True)
    assert marker.read_text() == "xx" and note.read_text() == NEW + "\n"
    assert "Exit code: 7" in log and "premature" not in log and "check-diagnostic" not in log, log
    bodies = [item[2] for item in server.calls]
    assert all(check not in json.dumps(body) for body in bodies)
    feedback = bodies[2]["input"][-2:]
    assert feedback[0] == {"role": "assistant", "content": "premature"}, feedback
    assert feedback[1]["role"] == "user" and "check-diagnostic" in feedback[1]["content"]
    assert "check-diagnostic" not in bodies[2]["instructions"]
    assert bodies[3]["input"][:len(bodies[2]["input"])] == bodies[2]["input"]
    assert OLD in next(o["output"] for o in bodies[3]["input"] if o.get("call_id") == "fresh" and "output" in o)
    saved, = (root / ".mint" / "sessions").rglob("*.json")
    state = saved.read_text()
    assert "verified" in state and "premature" not in state and "check-diagnostic" not in state, state
    step, = json.loads(state)["plan"]["steps"]
    assert step["ok"] == 4 and step["failed"] == 1 and step["status"] == "in_progress", step

    # A check cannot be bypassed by a confident direct response. Success needs no extra request.
    # 直接给出肯定答复不能跳过验收，一次通过时无需额外推理。
    ask([answer("verified")], ["run"], success=True, MINT_MAX_CALLS="1", MINT_MAX_STEPS="1")
    assert marker.read_text() == "xxx"
    ask([answer("unapproved")], ["no"])
    ask([answer("blocked")], [], options=("--hook", "pre_tool=exit 1"))
    assert marker.read_text() == "xxx"

    # A check consumes a tool slot and a second attempt requires a successful corrective action.
    # 检查占用工具额度，再次执行之前必须有成功的修正操作。
    note.write_text(OLD + "\n")
    ask([answer("unverified")], ["run"], MINT_MAX_STEPS="2")
    ask([answer("unverified")], ["run"], MINT_MAX_CALLS="2")
    ask([answer("unverified"), answer("still unverified")], ["run"])
    assert marker.read_text() == "xxxxxx"
    ask([answer("unverified"), completed(EDIT), answer("still broken")], ["run", "edit", "run"],
        command="printf x >> attempts; exit 4", options=("--resume", "fix"))
    assert marker.read_text() == "xxxxxxxx" and note.read_text() == NEW + "\n"
    recovered = saved.read_text()
    assert "still broken" not in recovered and "unverified" not in recovered
    assert json.loads(recovered)["plan"] == json.loads(state)["plan"]
    assert json.loads(recovered)["checkpoint_id"] != json.loads(state)["checkpoint_id"]

    # With no model tool batch before the first draft, a repair still uses the original token ledger.
    # 即使首份草稿之前没有模型工具批次，修正也必须沿用本轮原始额度。
    ask([answer("unverified")], ["run"], command="exit 7", MINT_TURN_OUTPUT_TOKENS="100")
    note.write_text(OLD + "\n")
    ask([answer("premature"), completed(EDIT), answer("stopped")], ["run", "reject-edit"], command="exit 7",
        MINT_MAX_CALLS="3", MINT_MAX_STEPS="3")
    assert note.read_text() == OLD + "\n"

    base = f"http://127.0.0.1:{server.server_port}"
    # One signed function call maps to multiple local reads and exactly one replay result.
    # 一次带签名的函数调用映射到多次本地读取，回放时仅返回一条结果。
    grouped = {"functionCall": {"name": "read_files", "id": "pair",
                                "args": {"paths": ["note.txt", "reason"]}},
               "thoughtSignature": "private-signature"}
    google = {"MINT_PROVIDER": "google", "GEMINI_MODEL": "gemini-test", "GEMINI_API_KEY": "mock-key",
              "GEMINI_BASE_URL": base + "/v1beta", "MINT_PRICE_PER_MTOK": "1,0.1,3"}
    end = gemini.reply({"text": "verified"})
    ask([gemini.reply(grouped), end], ["run"], command="true", success=True, MINT_MAX_CALLS="3", **google)
    initial, final = (item[2] for item in server.calls)
    assert any(f["name"] == "read_files" for f in initial["tools"][0]["functionDeclarations"])
    assert initial["tools"] == final["tools"] and final["toolConfig"]["functionCallingConfig"]["mode"] == "NONE"
    assert final["contents"][-2]["parts"] == [grouped]
    response, notice = final["contents"][-1]["parts"]
    pair = response["functionResponse"]
    assert pair["id"] == "pair" and pair["name"] == "read_files"
    assert OLD in pair["response"]["output"] and "check-diagnostic" in pair["response"]["output"]
    assert "Final text" in notice["text"]

    # A measured output budget leaves just two similar requests despite a larger hard step limit.
    # 根据实测输出预算仅剩约两次相同规模的请求，尽管最大请求次数仍较多。
    ask([gemini.reply(grouped), end], ["run"], command="true", success=True,
        MINT_TURN_OUTPUT_TOKENS="300", **google)
    limited = server.calls[-1][2]
    assert "about 2 similar requests" in limited["contents"][-1]["parts"][-1]["text"]
    assert "toolConfig" not in limited
    ask([gemini.reply(grouped, gemini.read("note.txt"))], [], MINT_MAX_CALLS="3", **google)

    # Fast batches stay quiet. Serial work gets guidance on the next normal request.
    # 批量执行不额外提示，连续单步执行时在下一次常规请求中提示。
    ask([gemini.reply(grouped), end], ["run"], command="true", success=True, **google)
    assert len(server.calls[1][2]["contents"][-1]["parts"]) == 1
    ask([gemini.reply(gemini.read("note.txt")), gemini.reply(gemini.read("reason")), end],
        ["run"], command="true", success=True, **google)
    first, second, third = (item[2] for item in server.calls)
    assert first["systemInstruction"] == second["systemInstruction"] == third["systemInstruction"]
    assert len(second["contents"][-1]["parts"]) == 1
    guidance = third["contents"][-1]["parts"][-1]["text"]
    assert "6 requests left" in guidance and "repair" in guidance and "standalone plan" in guidance

    # A repair is an ordinary assistant/user exchange, followed by the provider's native tool replay.
    # 修正使用普通的助手和用户消息，之后沿用各服务商原生的工具回放格式。
    chat = {"MINT_PROVIDER": "openai-chat", "MINT_CHAT_BASE_URL": base + "/v1",
            "MINT_CHAT_MODEL": "chat-test", "MINT_CHAT_API_KEY": "mock-chat-key"}
    messages = {"MINT_PROVIDER": "anthropic", "ANTHROPIC_BASE_URL": base,
                "ANTHROPIC_MODEL": "claude-test", "ANTHROPIC_API_KEY": "mock-anthropic-key"}
    chat_edit = chat_call("fix", "edit_file", EDIT["arguments"])
    messages_edit = tool("fix", "edit_file", **json.loads(EDIT["arguments"]))
    for settings, replies in (
        (chat, [chat_reply("draft"), chat_reply(tool_calls=[chat_edit], finish="tool_calls"), chat_reply("verified")]),
        (messages, [reply({"type": "text", "text": "draft"}), reply(messages_edit, stop="tool_use"),
                    reply({"type": "text", "text": "verified"})]),
    ):
        note.write_text(OLD + "\n")
        ask(replies, ["run", "edit", "run"], success=True, MINT_MAX_CALLS="3", MINT_MAX_STEPS="3", **settings)
        history = server.calls[1][2]["messages"]
        assert [m["role"] for m in history[-2:]] == ["assistant", "user"]
        assert text(history[-2]["content"]) == "draft" and "check-diagnostic" in text(history[-1]["content"])
        assert server.calls[2][2]["messages"][:len(history)] == history
    ask([chat_reply(refusal="Declined.")], [], **chat)


def test_rules_mode(mint, root, server):
    home = root / "home"
    home.mkdir()
    env = responses_env(root, server, MINT_HOME=str(home), PATH=os.defpath)
    check = "printf x >> verified"
    (home / "settings.json").write_text(json.dumps({"permissions": {
        "allow_commands": [check, "touch allowed", "touch denied file"],
        "allow_edits": ["ok.txt", "locked.txt"],
    }}), encoding="utf-8")
    (root / ".mint").mkdir()
    (root / ".mint/settings.json").write_text(json.dumps({"permissions": {
        "deny_commands": ["touch denied"], "deny_edits": ["locked.txt"],
        "allow_commands": ["touch untrusted"], "allow_edits": ["other.txt"],
    }}), encoding="utf-8")

    # Project denies still apply without trust. Only complete, trusted allow entries can authorize an action.
    # 未信任项目时拒绝规则仍生效，只有完整匹配的可信允许项才能授权操作。
    calls = [call("allowed", "run_command", command="touch allowed"),
             call("extended", "run_command", command="touch allowed extra"),
             call("denied", "run_command", command="touch denied file"),
             call("untrusted", "run_command", command="touch untrusted"),
             call("write", "create_file", path="ok.txt", content="ok"),
             call("locked", "create_file", path="locked.txt", content="no"),
             call("other", "create_file", path="other.txt", content="no")]
    flags = ["--json", "--shell", "--permission-mode", "rules", "--verify"]
    result = run_cli(mint, root, server, "--edit", *flags, check, "check permissions", env=env,
                     replies=[completed(*calls), answer("done")])
    assert result.returncode == 0 and not result.stderr, result
    assert json.loads(result.stdout.splitlines()[-1])["status"] == "completed"
    outputs = {item["call_id"]: item["output"] for item in server.calls[1][2]["input"]
               if item.get("type") == "function_call_output"}
    assert "Exit code: 0" in outputs["allowed"] and (root / "allowed").exists(), outputs
    assert (root / "ok.txt").read_text() == "ok" and (root / "verified").read_text() == "x"
    for key in ("denied", "locked"):
        assert "deny rule" in outputs[key], outputs
    for key in ("extended", "untrusted", "other"):
        assert "No exact allow rule" in outputs[key], outputs
    for name in ("extra", "denied", "file", "untrusted", "locked.txt", "other.txt"):
        assert not (root / name).exists(), name

    # A rejected completion check cannot commit a draft or trigger a repair request.
    # 被拒绝的验收命令不能提交草稿或触发修复请求。
    blocked = run_cli(mint, root, server, *flags, "touch missing", "verify", env=env, replies=[answer("draft")])
    final = json.loads(blocked.stdout.splitlines()[-1])
    assert blocked.returncode != 0 and final["status"] == "failed" and "No exact allow rule" in final["error"], blocked
    assert not (root / "missing").exists()


if __name__ == "__main__":
    run_scripted(test_verification)
    run_scripted(test_rules_mode)
