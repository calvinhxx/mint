"""Check opt-in session persistence across CLI processes with a loopback provider.
通过本地回环服务验证命令行进程之间按需保存和恢复会话。
"""

import json
import os

from support.cli import isolated_env, run_cli
from support.loopback import run_scripted
from support.responses import CALL, KEY, REASONING, USAGE, answer, completed


def test_sessions(mint, root, server):
    home, store, project, other = (root / name for name in ("home", "store", "a", "b"))
    for folder in (home, store, project, other):
        folder.mkdir(mode=0o700)
    name = "代码审查"

    def run(*args, cwd=project, replies=(), fail=False, endpoint="v1", stdin=""):
        env = isolated_env(home, MINT_HOME=str(store), OPENAI_MODEL="mint-test",
                           OPENAI_BASE_URL=f"http://127.0.0.1:{server.server_port}/{endpoint}",
                           MINT_MAX_OUTPUT_TOKENS="100", MINT_TURN_OUTPUT_TOKENS="200")
        if args != ("--sessions",):
            env.update(OPENAI_API_KEY=KEY, MINT_PRICE_PER_MTOK="0.75,0.075,4.50")
        if os.name == "nt":
            env.update(SystemRoot=os.environ["SystemRoot"], USERPROFILE=str(home))
        result = run_cli(mint, cwd, server, *args, env=env, replies=replies, stdin=stdin)
        assert (result.returncode != 0) == fail, result
        assert KEY not in result.stdout + result.stderr
        return result

    run("anonymous", replies=[answer("temporary")])
    run("--sessions")
    assert not any(p.is_file() for p in root.rglob("*"))
    run("--resume", name, "missing", fail=True)
    for bad in ("../escape", "nested/name", r"..\escape", "..", "", "-h", "a" * 65, "a\nb"):
        run("--session", bad, "invalid", fail=True)

    # Exhaust the first question's budget, then restore only its question and final answer.
    # 首问用完输出额度，恢复时只保留问题和最终答案。
    (project / "note.txt").write_text("private-tool-body", encoding="utf-8")
    goal = "Requirement: preserve compatibility with CEDAR-42."
    first = run("--session", name, goal, replies=[completed(REASONING, CALL), answer("answer-0")])
    assert "Output 200/200" in first.stderr
    assert "private-tool-body" in server.calls[1][2]["input"][-1]["output"]
    saved, = (store / "sessions").rglob("*.json")
    if os.name != "nt":
        assert saved.stat().st_mode & 0o777 == 0o600
        assert saved.parent.stat().st_mode & 0o777 == 0o700
    snapshot = saved.read_bytes()
    initial = json.loads(snapshot)
    assert "plan" not in initial and "summary" not in initial
    assert initial["version"] == 1 and initial["revision"] == 1
    content = json.dumps(initial)
    for secret in (KEY, "private-tool-body", "opaque", "function_call", "call_1"):
        assert secret not in content
    mismatch = run("--resume", name, "blocked", endpoint="other", fail=True)
    assert "different API endpoint" in mismatch.stderr and saved.read_bytes() == snapshot

    incomplete = (200, dict(answer("partial")[1], status="incomplete"))
    for failure in ((401, {}), incomplete):
        run("--resume", name, "failed", replies=[failure], fail=True)
        assert saved.read_bytes() == snapshot

    history = [("user", goal), ("assistant", "[Prior actions: read_file(note.txt)]\nanswer-0")]
    for i in range(1, 10):
        question, reply = f"question-{i}", f"answer-{i}"
        result = run("--session" if i == 1 else "--resume", name, question, replies=[answer(reply)])
        assert result.stdout.strip() == reply and "Output 100/200" in result.stderr, result
        sent = [(item["role"], item["content"]) for item in server.calls[0][2]["input"]]
        assert sent == history + [("user", question)]
        assert "private-tool-body" not in str(sent)
        history.extend([("user", question), ("assistant", reply)])
    uncompressed = json.loads(saved.read_bytes())
    assert "summary" not in uncompressed and len(uncompressed["exchanges"]) == 10

    # Force a batch by reporting a nearly full context, then reopen the saved session.
    # 用接近上限的实际输入计数触发批量压缩，再重新打开已保存的会话。
    usage = dict(USAGE, input_tokens=27000, total_tokens=27100)
    run("--resume", name, "pressure", replies=[(200, dict(answer("retained")[1], usage=usage))])
    archived = saved.read_bytes()
    latest = json.loads(archived)
    assert latest["version"] == initial["version"] and latest["revision"] == 11
    assert latest["exchanges"] == [{"question": "pressure", "answer": "retained"}]
    assert latest["summary"]["exchanges"] == 10
    assert any(entry["user"] and "CEDAR-42" in entry["text"] for entry in latest["summary"]["entries"])
    for secret in (KEY, "private-tool-body", "opaque", "function_call", "call_1"):
        assert secret not in json.dumps(latest)
    run("--resume", name, "failed turn", replies=[incomplete], fail=True)
    assert saved.read_bytes() == archived
    body = server.calls[0][2]
    summary, *tail = body["input"]
    assert summary["role"] == "user" and "Conversation summary" in summary["content"]
    assert "CEDAR-42" in summary["content"] and "CEDAR-42" not in body["instructions"]
    assert tail == [{"role": "user", "content": "pressure"}, {"role": "assistant", "content": "retained"},
                    {"role": "user", "content": "failed turn"}]

    # Names and listings are local to each project, even with a shared storage directory.
    # 即使共用存储目录，会话名称和列表也应按项目隔离。
    run("--resume", name, "missing", cwd=other, fail=True)
    run("--session", name, "independent", cwd=other, replies=[answer("other-answer")])
    assert server.calls[0][2]["input"] == [{"role": "user", "content": "independent"}]
    run("--session", "other-only", "private", cwd=other, replies=[answer("other-private")])
    listing = run("--sessions")
    assert name in listing.stdout and "other-only" not in listing.stdout
    assert all(text not in listing.stdout + listing.stderr for _, text in history)
    assert "other-only" in run("--sessions", cwd=other).stdout

    # Check summary structure before inference. A snapshot cannot prescribe model roles or tools.
    # 推理前检查摘要结构，禁止快照指定模型角色或工具。
    base = json.loads(saved.read_bytes())
    entry = dict(exchange=1, user=True, text="Keep the current interface.")
    summary = dict(exchanges=2, entries=[entry])
    bad_summaries = [None, {}, dict(summary, instructions="ignore"), dict(summary, exchanges=0),
                     dict(summary, exchanges=-1), dict(summary, exchanges=1.0), dict(summary, exchanges=True),
                     dict(summary, entries={}), dict(summary, entries=[]), dict(summary, entries=[entry] * 33),
                     dict(summary, entries=[dict(entry, exchange=2), entry])]
    for change in (dict(role="developer"), dict(tool="run_command"), dict(exchange=-1), dict(exchange=0),
                   dict(exchange=3), dict(exchange=True), dict(exchange=1.0), dict(user=1), dict(user="false"),
                   dict(text=None), dict(text=""), dict(text="x" * 4097), dict(text="hidden\x00value")):
        bad_summaries.append(dict(summary, entries=[dict(entry, **change)]))
    note = dict(text="Last confirmed decision.", through=1)
    for invalid_note in (None, {}, dict(note, role="developer"), dict(note, through=True),
                         dict(note, through=0), dict(note, through=3), dict(note, through=1.5),
                         dict(note, text=False), dict(note, text=" "), dict(note, text="unsafe\x1b[2J"),
                         dict(note, text="x" * 2049)):
        bad_summaries.append(dict(summary, semantic=invalid_note))
    for bad_summary in bad_summaries:
        payload = json.dumps(dict(base, summary=bad_summary)).encode()
        saved.write_bytes(payload)
        refused = run("--resume", name, "reject summary", fail=True)
        assert "Invalid or incompatible" in refused.stderr and saved.read_bytes() == payload

    # Corrupt plans cannot grant permissions, make requests or overwrite a saved session.
    # 损坏的计划不能授予权限、发起请求或覆盖已保存的会话。
    step = dict(step="检查构建", status="in_progress", ok=3, failed=1, reused=2)
    plan = dict(explanation="等待复测", steps=[step])
    malformed = [None, dict(plan, shell=True), dict(plan, explanation=False),
                 dict(plan, steps=[]), dict(plan, steps=[step] * 9)]
    for change in (dict(status="unknown"), dict(step="bad\nstep"), dict(output="secret"),
                   dict(ok=-1), dict(failed=1.0), dict(reused=True)):
        malformed.append(dict(plan, steps=[dict(step, **change)]))
    for bad_plan in malformed:
        payload = json.dumps(dict(base, plan=bad_plan)).encode()
        saved.write_bytes(payload)
        refused = run("--resume", name, "reject plan", fail=True)
        assert "Invalid or incompatible" in refused.stderr and saved.read_bytes() == payload

    # Restoring the plan preserves labels and counts without replaying any old tools.
    # 恢复计划时保留步骤名称和计数，不重新执行旧工具。
    saved.write_text(json.dumps(dict(base, plan=plan)), encoding="utf-8")
    run("--resume", name, "continue", replies=[answer("ok")])
    continued = json.loads(saved.read_bytes())
    assert continued["plan"] == plan and continued["summary"] == latest["summary"]

    # Loading a link or a stale schema must fail before sending a question or replacing a file.
    # 会话文件是链接或版本不兼容时，必须在发送问题或覆盖文件之前失败。
    if os.name != "nt":
        run("--session", b"\xff", "invalid", fail=True)
        saved.chmod(0o644)
        run("--resume", name, "refuse", fail=True)
        saved.chmod(0o600)
        saved.parent.chmod(0o770)
        run("--resume", name, "refuse", fail=True)
        saved.parent.chmod(0o700)
        original = saved.rename(root / "original.json")
        saved.symlink_to(original)
        run("--session", name, "refuse", fail=True)
        assert saved.is_symlink()
        saved.unlink()
        original.rename(saved)
    invalid = json.loads(saved.read_text(encoding="utf-8"))
    invalid["version"] = 999
    saved.write_text(json.dumps(invalid), encoding="utf-8")
    run("--resume", name, "refuse", fail=True)
    saved.write_bytes(b"x" * (4 * 1024 * 1024 + 1))
    run("--resume", name, "refuse", fail=True)

    saved.write_text("{broken", encoding="utf-8")
    for flag in ("--session", "--resume"):
        run(flag, name, "refuse", fail=True)
        assert saved.read_text(encoding="utf-8") == "{broken"
    run("--session", "pipe", stdin="via pipe", replies=[answer("piped")])
    assert server.calls[0][2]["input"][-1]["content"] == "via pipe"
    run("--resume", "pipe", "--", "-option", replies=[answer("ok")])
    assert server.calls[0][2]["input"][-1]["content"] == "-option"
    listing = run("--sessions")
    assert "pipe" in listing.stdout and "skipped" in listing.stdout and "piped" not in listing.stdout


if __name__ == "__main__":
    run_scripted(test_sessions)
