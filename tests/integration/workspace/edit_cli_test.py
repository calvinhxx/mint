"""Check file previews and per-change consent with a pseudo-terminal and loopback server.
用伪终端和本地回环服务验证文件预览与逐次写入确认。
"""

import json
import signal
import subprocess

from support.cli import responses_env
from support.approvals import EDIT, NEW, OLD, approval_process, preview
from support.loopback import run_scripted
from support.responses import MESSAGE, call, check_replay, completed
from support.terminal import read_until, send_line, terminal

CREATE = call("create", "create_file", path="new.txt", content="gamma-created\n")


def test_edit(mint, root, server):
    env = responses_env(root, server, PATH=str(root))
    note, created = root / "note.txt", root / "new.txt"
    note.write_text(OLD + "\n")
    command = [mint, "--edit", "change files"]

    def script(items):
        server.calls = []
        server.replies = [completed(*items), completed(MESSAGE)]

    def results(items, editable):
        first, second = [body for _, _, body in server.calls]
        writes = {"edit_file", "create_file"}
        advertised = {t["name"] for t in first["tools"]}
        assert advertised & writes == (writes if editable else set())
        assert first["prompt_cache_key"] == ("mint-edit-v1" if editable else "mint-readonly-v1")
        assert first["tools"] == second["tools"] and first["instructions"] == second["instructions"]
        return check_replay(first["input"], second["input"], items)

    # A fabricated write call cannot enable editing in the default mode.
    # 默认模式下，伪造的写入请求也无法开启编辑。
    script([EDIT, CREATE])
    result = subprocess.run([mint, "change files"], env=env, cwd=root, input=b"yes\n",
                            capture_output=True, timeout=5)
    assert result.returncode == 0 and result.stdout == b"found it\n", result
    assert all(text.startswith("Tool error") for text in results([EDIT, CREATE], False).values())
    assert note.read_text() == OLD + "\n" and not created.exists()

    # Both stdin and stderr must be terminals before the first model request.
    # 首次请求模型前，标准输入和标准错误都必须连接到终端。
    server.calls = []
    with terminal() as (master, slave):
        for stdin, stderr in [(slave, subprocess.PIPE), (subprocess.DEVNULL, slave)]:
            result = subprocess.run(command, env=env, cwd=root, stdin=stdin,
                                    stdout=subprocess.PIPE, stderr=stderr, timeout=5)
            assert result.returncode != 0 and not server.calls, result

    def edit(items, choices, *, race=False, queued=False, save=False):
        script(items)
        args = [mint, "--session", "work", "--edit", "change files"] if save else command
        with approval_process(args, root, env, b"yes\n" if queued else b"") as (master, process):
            for i, choice in enumerate(choices):
                shown = preview(master)
                assert "@@ -" in shown and "+++ b/" in shown
                if items[i] == CREATE:
                    assert "new.txt" in shown and "gamma-created" in shown and not created.exists(), shown
                else:
                    assert "note.txt" in shown and OLD in shown and NEW in shown, shown
                    assert note.read_text() == (NEW if i == 1 else OLD) + "\n"
                if race:
                    # Keep the match valid so only a stale preview can block the edit.
                    # 保留待替换的文字，确保拒绝修改是因为预览已过期。
                    note.write_text("external change\n" + OLD + "\n")
                if choice is None:
                    process.send_signal(signal.SIGINT)
                    stdout, _ = process.communicate(timeout=5)
                    assert process.returncode != 0 and not stdout and len(server.calls) == 1
                    return
                send_line(master, choice)
            stdout, _ = process.communicate(timeout=5)
            assert process.returncode == 0 and stdout == b"found it\n", stdout
            return results(items, True)

    for decline in ("", "n"):
        assert edit([EDIT], [decline])["edit"].startswith("Tool error")
        assert note.read_text() == OLD + "\n"
    declined_with_reason = edit([EDIT], ["n keep alpha"])["edit"]
    assert declined_with_reason.startswith("Tool error") and "keep alpha" in declined_with_reason, declined_with_reason
    assert note.read_text() == OLD + "\n"
    assert edit([EDIT], ["n"], queued=True)["edit"].startswith("Tool error")
    assert note.read_text() == OLD + "\n"
    edit([EDIT], [None])
    assert note.read_text() == OLD + "\n"
    assert edit([EDIT], ["yes"], race=True)["edit"].startswith("Tool error")
    assert note.read_text() == "external change\n" + OLD + "\n"

    # Verify session-wide "always" approval skips prompting on the next edit in the same run.
    # 验证会话级 “always” 放行会跳过同一运行中后续编辑的确认提示。
    note.write_text(OLD + "\n")
    always_out = edit([EDIT, CREATE], ["always"])
    assert all(not always_out[key].startswith("Tool error") for key in ("edit", "create")), always_out
    assert note.read_text() == NEW + "\n" and created.read_text() == "gamma-created\n"
    created.unlink()

    # Read fresh data after writing, then undo and request the same edit again.
    # 写入后重新读取文件，再还原内容并请求相同的修改，验证每次写入都需要确认。
    note.write_text(OLD + "\n")
    read = call("before", "read_file", path="note.txt", offset=None, limit=None)
    undo = call("undo", "edit_file", path="note.txt", old_text=NEW, new_text=OLD)
    batch = [read, EDIT, dict(read, call_id="after"), undo, dict(EDIT, call_id="again")]
    output = edit(batch, ["y", "yes", "n"])
    assert OLD in output["before"] and NEW in output["after"]
    assert all(not output[key].startswith("Tool error") for key in ("edit", "undo"))
    assert output["again"].startswith("Tool error") and note.read_text() == OLD + "\n"
    assert not edit([CREATE], ["yes"], save=True)["create"].startswith("Tool error")
    assert created.read_text() == "gamma-created\n"

    # Restoring a named session cannot restore permission to write.
    # 恢复命名会话不能恢复写入权限。
    script([EDIT])
    result = subprocess.run([mint, "--resume", "work", "again"], env=env, cwd=root,
                            input=b"yes\n", capture_output=True, timeout=5)
    assert result.returncode == 0 and results([EDIT], False)["edit"].startswith("Tool error")
    assert note.read_text() == OLD + "\n"

    # A named one-shot edit can be reviewed and undone in a later interactive process.
    # 命名单次提问中的文件修改可以在后续交互进程中查看和撤销。
    count = len(server.calls)
    with approval_process([mint, "--edit", "--resume", "work"], root, env) as (master, process):
        read_until(master)
        send_line(master, "/diff")
        assert "+++ b/new.txt" in read_until(master)
        send_line(master, "/undo")
        assert "new.txt" in read_until(master, "Undo this checkpoint? [undo/N] ")
        send_line(master, "undo")
        assert "Undid checkpoint" in read_until(master)
        send_line(master, "/exit")
        process.communicate(timeout=5)
        assert process.returncode == 0 and not created.exists() and len(server.calls) == count

    # Follow a grant through task boundaries and changes of conversation.
    # 检查授权在任务边界与会话切换时的生命周期。
    project = root / "permissions-project"
    (project / ".mint").mkdir(parents=True)
    (project / ".mint/settings.json").write_text(json.dumps({
        "permissions": {"allow_edits": ["new.txt", "auto.txt"], "deny_edits": ["new.txt"]},
    }), encoding="utf-8")
    home = root / "permissions-home"
    home.mkdir()
    (home / "config.json").write_text('{"max_steps":9,"max_calls":30}', encoding="utf-8")
    (home / "settings.json").write_text('{"permissions":{"deny_commands":["hidden-rule"]}}', encoding="utf-8")
    scoped_env = dict(env, MINT_HOME=str(home), MINT_MAX_CALLS="22")
    current = project / "note.txt"
    current.write_text(OLD + "\n", encoding="utf-8")
    auto = call("auto", "create_file", path="auto.txt", content="hello")
    for policy in ("ask", "auto-edit", "yolo"):
        with approval_process([mint, "--edit", "--permission-mode", policy], project, scoped_env) as (master, process):
            banner = read_until(master)
            assert f"mode={policy}" in banner and "with approval" not in banner, banner
            for command_name in ("/status", "/permissions"):
                send_line(master, command_name)
                assert f"mode={policy}" in read_until(master)
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0
    with approval_process([mint, "--edit", "--session", "one", "--trust-project"],
                          project, scoped_env) as (master, process):
        read_until(master)

        def local(line):
            before = len(server.calls)
            send_line(master, line)
            output = read_until(master)
            assert len(server.calls) == before
            return output

        def apply(items, *choices):
            script(items)
            send_line(master, "change files")
            for choice in choices:
                shown = preview(master)
                assert "f = this file" in shown and "t = all edits this turn" in shown
                send_line(master, choice)
            read_until(master)
            assert not server.replies
            return results(items, True)

        config = local("/config")
        for item in ("Project settings.json  loaded  (trusted)", "Max steps  9  (config.json)",
                     "Max calls  22  (MINT_MAX_CALLS)", "File rules  allow=2  deny=1"):
            assert item in config, config
        assert "hidden-rule" not in config and scoped_env["OPENAI_API_KEY"] not in config
        assert "Use /permissions" in local("/permissions invalid")
        output = apply([EDIT, CREATE, auto], "a")
        assert "permission deny rule" in output["create"] and not (project / "new.txt").exists()
        assert "edits=all" in local("/permissions")
        assert "Forked" in local("/fork two")
        assert "edits=ask" in local("/permissions")
        apply([undo], "f")
        assert "files=1" in local("/permissions")
        other = call("other", "create_file", path="other.txt", content="protected")
        apply([EDIT, other], "n")
        assert current.read_text() == NEW + "\n" and not (project / "other.txt").exists()
        assert "Resumed" in local("/resume one")
        assert "files=0" in local("/permissions")
        apply([undo, other], "t")
        assert (project / "other.txt").read_text() == "protected"
        apply([EDIT], "a")
        assert "Session grants cleared" in local("/permissions reset")
        assert "edits=ask" in local("/permissions")
        apply([undo], "a")
        local("/new")
        assert "edits=ask" in local("/permissions")
        send_line(master, "/exit")
        process.communicate(timeout=5)
        assert process.returncode == 0


if __name__ == "__main__":
    run_scripted(test_edit)
