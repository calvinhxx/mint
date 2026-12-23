"""Resume a partial undo across CLI processes without replaying completed paths.
跨多个命令行进程继续未完成的撤销，跳过已经恢复的路径。
"""

from contextlib import contextmanager
import json

from .fixtures import UNDO_PROMPT, checkpoint_env, state
from support.approvals import EDIT, NEW, OLD, approval_process, preview
from support.loopback import run_scripted
from support.responses import MESSAGE, call, completed
from support.terminal import read_until, send_line

SECOND = call("second", "edit_file", path="other.txt", old_text="before", new_text="after")
CREATE = call("create", "create_file", path="new.txt", content="from Mint\n")
ORIGINAL = f"private-user-line\r\n{OLD}\r\n用户草稿".encode()
EDITED = ORIGINAL.replace(OLD.encode(), NEW.encode())


def test_undo_resume(mint, root, server):
    server.calls, server.replies = [], []

    def env(project):
        return checkpoint_env(root, server, root / (project.name + "-store"))

    def fixture(name, *, newer=False):
        project = root / name
        project.mkdir()
        note, other, created = (project / child for child in ("note.txt", "other.txt", "new.txt"))
        note.write_bytes(ORIGINAL)
        note.chmod(0o751)
        other.write_bytes(b"before\n")
        count = len(server.calls)
        server.replies = [completed(EDIT, SECOND, CREATE), completed(MESSAGE)]
        with approval_process([mint, "--edit", "--session", "work"], project, env(project)) as (master, process):
            read_until(master)
            send_line(master, "edit three files")
            for path in (note, other, created):
                assert path.name in preview(master)
                send_line(master, "yes")
            assert "Checkpoint #1" in read_until(master)
            if newer:
                server.replies = [completed(call("later", "create_file", path="later.txt", content="mint")),
                                  completed(MESSAGE)]
                send_line(master, "edit another file")
                preview(master)
                send_line(master, "yes")
                assert "Checkpoint #2" in read_until(master)
                (project / "later.txt").write_bytes(b"user edit")
            send_line(master, "/exit")
            process.communicate(timeout=5)
            assert process.returncode == 0 and len(server.calls) == count + (4 if newer else 2) and not server.replies
        assert note.read_bytes() == EDITED and other.read_bytes() == b"after\n"
        assert created.read_bytes() == b"from Mint\n"

        # Simulate the durable receipt after the first reverse-order deletion. Native tests kill a real writer.
        # 模拟逆序撤销时首次删除完成后持久化的回执。原生测试会在相应时点强制终止实际写入进程。
        created.unlink()
        snapshot, = (root / (name + "-store")).rglob("*.json")
        data = json.loads(snapshot.read_bytes())
        data["revision"] += 1
        data["undo"] = {"base": data["checkpoint_id"], "checkpoint": 1, "total": 3,
                        "completed": ["removed"], "pending": ""}
        if newer:
            data["undo"]["newer"] = 1
        snapshot.write_text(json.dumps(data), encoding="utf-8")
        created.write_bytes(b"recreated by the user\n")
        return project, snapshot

    @contextmanager
    def chat(project, *args):
        count = len(server.calls)
        with approval_process([mint, *args], project, env(project)) as (master, process):
            def local(command, reply=None):
                send_line(master, command)
                if reply is not None:
                    shown = read_until(master, UNDO_PROMPT)
                    assert "note.txt" in shown and "other.txt" in shown and "new.txt" not in shown, shown
                    send_line(master, reply)
                output = read_until(master)
                assert len(server.calls) == count, (command, output)
                return output

            read_until(master)
            yield local
            send_line(master, "/exit")
            stdout, _ = process.communicate(timeout=5)
            assert process.returncode == 0 and not stdout and len(server.calls) == count

    project, snapshot = fixture("continue")
    note, other, created = (project / child for child in ("note.txt", "other.txt", "new.txt"))
    original = [state(path) for path in (note, other, created)]
    with chat(project) as local:
        assert "unfinished undo" in local("/sessions")
        resumed = local("/resume work")
        assert "Recovered interrupted undo" in resumed and "2" in resumed, resumed
        for output in (local("/checkpoints"), local("/diff 1")):
            assert "note.txt" in output and "other.txt" in output and "new.txt" not in output, output
        assert "--edit" in local("/undo")
    assert [state(path) for path in (note, other, created)] == original

    # Restart between inspection, declining approval and explicit confirmation.
    # 在查看、拒绝审批和明确确认之间分别重启进程。
    with chat(project, "--edit", "--resume", "work") as local:
        local("/undo", reply="")
        assert "Checkpoint #1" in local("/checkpoints")
    assert [state(path) for path in (note, other, created)] == original
    with chat(project, "--edit") as local:
        assert "Resumed work" in local("/resume work")
        assert "Undid checkpoint #1" in local("/undo 1", reply="undo")
    assert note.read_bytes() == ORIGINAL and note.stat().st_mode & 0o777 == 0o751
    assert other.read_bytes() == b"before\n" and state(created) == original[2]
    assert "undo" not in json.loads(snapshot.read_bytes())
    with chat(project, "--edit", "--resume", "work") as local:
        assert "No checkpoints" in local("/undo")

    # Report the interrupted group's remaining paths, even when the latest group is blocked.
    # 即使最新检查点存在冲突，也要按实际中断的检查点报告剩余文件。
    project, _ = fixture("earlier", newer=True)
    protected = {p: state(p) for p in (project / "later.txt", project / "new.txt")}
    with chat(project, "--edit") as local:
        report = local("/resume work")
        assert "checkpoint #1. 1/3 completed, 2 remaining" in report and "/undo 1" in report, report
        assert "later.txt" in local("/undo")
        assert "Undid checkpoint #1" in local("/undo 1", reply="undo")
        assert "Checkpoint #2" in local("/diff")
    assert (project / "note.txt").read_bytes() == ORIGINAL and (project / "other.txt").read_bytes() == b"before\n"
    assert all(state(path) == value for path, value in protected.items())

    # A conflict on the path restored last must block every remaining write.
    # 最后才会处理的路径出现冲突，也要阻止全部剩余写入。
    project, _ = fixture("conflict")
    (project / "note.txt").write_bytes(EDITED + b"\r\nuser change")
    before = {path: state(path) for path in project.iterdir()}
    with chat(project, "--edit") as local:
        assert "Recovered interrupted undo" in local("/resume work")
        refused = local("/undo 1")
        assert "changed" in refused and "note.txt" in refused, refused
        assert "other.txt" in local("/checkpoints")
    assert {path: state(path) for path in project.iterdir()} == before

    # Invalid progress cannot authorize a different generation or hide an outstanding edit.
    # 无效进度不能授权其他存档版本，也不能隐去尚未撤销的修改。
    project, snapshot = fixture("corrupt")
    archive, = snapshot.parent.glob("*.checkpoints")
    before = {path: state(path) for path in [*project.iterdir(), archive]}
    data = json.loads(snapshot.read_bytes())
    with chat(project, "--edit") as local:
        partial = {"hunks": [1], "slots": [0], "hunk_checksum": 42, "completed": ["hunks-done:version"]}
        for bad in ({"base": "0" * 32}, {"checkpoint": 2}, {"total": 2},
                    {"hunks": [1]}, {"hunk_checksum": 3}, {**partial, "hunk_checksum": -2},
                    {**partial, "hunks": [0]}, {**partial, "hunks": [2]}, {**partial, "hunks": ["1"]},
                    {**partial, "hunks": []}, {**partial, "hunks": [1, 1]}, {**partial, "slots": [2]},
                    {**partial, "completed": ["restored:version"]}, {**partial, "completed": ["removed"]},
                    {"newer": 0}, {"newer": 1}, {"newer": -1}, {"newer": "1"}, {"newer": 12},
                    {"completed": ["removed", "removed"]}, {"slots": []}, {"slots": [3]},
                    {"slots": [0]}, {"slots": [-1]}, {"slots": [2, 1]}, {"slots": ["2"]},
                    {"slots": [2, 2], "pending": "remove"}, {"completed": ["skipped"]},
                    {"slots": [1, 2], "completed": ["skipped", "removed"]}):
            invalid = dict(data, undo={**data["undo"], **bad})
            snapshot.write_text(json.dumps(invalid), encoding="utf-8")
            preserved = state(snapshot)
            refused = local("/resume work")
            assert "mint:" in refused and "Resumed work" not in refused, refused
            assert "No checkpoints" in local("/checkpoints")
            assert state(snapshot) == preserved and all(state(path) == value for path, value in before.items())


if __name__ == "__main__":
    run_scripted(test_undo_resume)
