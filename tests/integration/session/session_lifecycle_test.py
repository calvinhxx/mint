"""Verify /fork, /sessions delete, provenance, and /export in a pseudo-terminal.
在伪终端中验证 /fork、/sessions delete、来源记录及 /export。
"""

from functools import partial

from support.cli import responses_env
from support.loopback import run_scripted
from support.responses import answer, call, completed
from support.terminal import read_until, send_line, terminal, terminal_process


def test_session_lifecycle(mint, root, server):
    server.calls, server.replies = [], []
    env = responses_env(root, server, PATH=str(root))
    with terminal() as (master, slave), terminal_process([mint], root, env, slave) as process:
        until = partial(read_until, master)
        until()
        server.replies.append(answer("a1"))
        send_line(master, "q1")
        until()
        send_line(master, "/save parent")
        assert "Saved parent" in until()
        send_line(master, "/fork branch")
        assert "Forked to branch (from parent@r1)" in until()
        server.replies.append(answer("a2"))
        send_line(master, "q2")
        until()
        send_line(master, "/sessions")
        sessions = until()
        assert "parent" in sessions and "branch" in sessions and "forked_from=parent@r1" in sessions, sessions

        send_line(master, "/sessions rename Runtime audit")
        assert "ID branch" in until()
        send_line(master, "/sessions search Runtime")
        assert "branch  Runtime audit" in until()
        send_line(master, "/sessions search bran")
        assert "branch" in until()
        send_line(master, "/timeline fork 1 earlier")
        assert "Forked through #1" in until()
        send_line(master, "/history")
        early = until()
        assert "q1" in early and "q2" not in early
        send_line(master, "/resume branch")
        assert "Resumed branch" in until()
        send_line(master, "/timeline 2")
        assert "Exchange #2" in until("Action> ")
        send_line(master, "1")
        assert "a2" in until()

        # Switching back to parent keeps its history separate without duplicating run spend.
        # 切回父会话后历史独立，且进程累计费用不重复计算。
        send_line(master, "/resume parent")
        until()
        send_line(master, "/history")
        hist = until()
        assert "q1" in hist and "q2" not in hist, hist
        send_line(master, "/budget")
        assert "Run  2 requests" in until()

        # Deleting the active session is rejected; deleting an inactive one succeeds.
        # 禁止删除当前活动会话，允许删除非活动会话。
        send_line(master, "/sessions delete parent")
        assert "active session" in until()
        send_line(master, "/resume branch")
        until()
        send_line(master, "/sessions delete parent")
        assert "Deleted session parent" in until()
        send_line(master, "/sessions")
        assert "parent  " not in until()

        # Exporting creates a new Markdown file and refuses to overwrite it.
        # 导出创建新的 Markdown 文件并拒绝覆盖已有文件。
        send_line(master, "/export notes.md")
        assert "Exported conversation to notes.md" in until()
        exported = (root / "notes.md").read_text(encoding="utf-8")
        assert "# Mint Conversation" in exported and "Forked from: parent@r1" in exported
        assert "q1" in exported and "q2" in exported
        send_line(master, "/export notes.md")
        assert "already exists" in until()

        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
        assert len(server.calls) == 2 and not server.replies

    image = root / "startup.png"
    image.write_bytes(b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR")
    args = [mint, "--resume", "branch", "--attach", str(image)]
    with terminal() as (master, slave), terminal_process(args, root, env, slave) as process:
        read_until(master)
        send_line(master, "/attach list")
        assert "startup.png" in read_until(master)
        send_line(master, "/resume earlier")
        output = read_until(master)
        assert "Resumed earlier" in output and "Pending attachments cleared" in output
        send_line(master, "/attach list")
        assert "No queued attachments" in read_until(master)
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0


def test_rewind_plans(mint, root, server):
    server.calls, server.replies = [], []
    env = responses_env(root, server, TERM="dumb", MINT_HOME=str(root / "rewind"))
    with terminal() as (master, slave), terminal_process([mint, "--auto-session"], root, env, slave) as process:
        def submit(line):
            send_line(master, line)
            return read_until(master)

        assert "Started auto-" in read_until(master)
        submit("/stream off")
        for tag in ("alpha", "beta"):
            steps = [{"step": tag + "-goal", "status": "in_progress"}]
            server.replies = [completed(call(tag, "update_plan", steps=steps, explanation=None)), answer(tag + "-reply")]
            assert tag + "-reply" in submit(tag + "-prompt")
            assert tag + "-goal" in submit("/plan")
        assert "turns=2" in submit("/status")
        submit("/new")
        send_line(master, "/resume")
        assert "auto-" in read_until(master, "Session> ")
        assert "Resumed auto-" in submit("1")
        send_line(master, "/rewind pick")
        choices = read_until(master, "Rewind> ")
        assert "Before #2  beta-prompt" in choices and "Before #1  alpha-prompt" in choices, choices
        assert "1 retained" in submit("1")
        plan = submit("/plan")
        assert "alpha-goal" in plan and "beta-goal" not in plan, plan
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # The persisted rewind must be visible in a new process and its next model request.
    # 在新进程及其下一次模型请求中检查回退结果已持久化。
    with terminal() as (master, slave), terminal_process([mint, "--resume-last"], root, env, slave) as process:
        assert "Resumed auto-" in read_until(master)
        send_line(master, "/rewind")
        assert "0 retained" in read_until(master)
        server.replies = [answer("fresh")]
        send_line(master, "start again")
        assert "fresh" in read_until(master)
        latest = str(server.calls[-1][2]["input"])
        assert "alpha-" not in latest and "beta-" not in latest, latest
        # Unsaved archived context survives rewinding every retained exchange.
        # 回退所有保留的问答后，未保存的归档上下文依然需要保护。
        send_line(master, "/new")
        read_until(master)
        for prompt in ("first local", "second local"):
            server.replies = [answer("archivable")]
            send_line(master, prompt)
            assert "archivable" in read_until(master)
        send_line(master, "/timeline 1")
        assert "Summarize locally" in read_until(master, "Action> ")
        send_line(master, "3")
        assert "Archived through #1" in read_until(master)
        send_line(master, "/rewind")
        assert "0 retained" in read_until(master)
        send_line(master, "/resume missing")
        assert "Save or clear" in read_until(master)
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
        assert len(server.calls) == 7 and not server.replies


if __name__ == "__main__":
    run_scripted(test_session_lifecycle)
    run_scripted(test_rewind_plans)
