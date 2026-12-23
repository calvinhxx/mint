"""Undo independent paths across saved checkpoints without revisiting later user edits.
跨已保存的检查点撤销独立文件，保留用户后续的修改。
"""

from functools import partial
from contextlib import contextmanager

from .fixtures import checkpoint_env, diff_paths, edit_turn, local_command, state
from support.approvals import EDIT, NEW, OLD, approval_process
from support.loopback import run_scripted
from support.responses import call
from support.terminal import read_until, send_line


def test_cross_checkpoint_undo(mint, root, server):
    project = root / "project"
    project.mkdir()
    env = checkpoint_env(root, server)
    server.calls, server.replies = [], []
    note, shared, older, late, middle, latest = (project / name for name in
        ("note.txt", "shared.txt", "older.txt", "late.txt", "middle.txt", "latest.txt"))
    original = f"用户草稿\r\n{OLD}\r\n".encode()
    note.write_bytes(original)

    def create(path):
        return call(path.stem, "create_file", path=path.name, content="created\n")

    @contextmanager
    def chat(mode):
        with approval_process([mint, "--edit", mode, "work"], project, env) as (master, process):
            read_until(master)
            if mode == "--session":
                turns = [
                    (EDIT, create(shared), create(older), create(late)),
                    (call("second", "edit_file", path=shared.name, old_text="created", new_text="second"),
                     create(middle)),
                    (call("third", "edit_file", path=note.name, old_text=NEW, new_text="third"), create(latest)),
                ]
                for index, edits in enumerate(turns, 1):
                    output = edit_turn(master, server, f"edit files {index}", edits)
                    assert f"Checkpoint #{index}" in output, output
            assert len(server.calls) == 6
            yield partial(local_command, master, server)
            send_line(master, "/exit")
            process.communicate(timeout=5)
            assert process.returncode == 0 and len(server.calls) == 6

    with chat("--session") as local:
        latest.write_bytes(b"user changed the newest file")
        protected = state(latest)
        baseline = {p: state(p) for p in (note, shared, older, late, middle)}
        listing = local("/checkpoints")
        assert "note.txt  [newer checkpoint #3]" in listing and "shared.txt  [newer checkpoint #2]" in listing, listing
        refusal = local("/undo 1 shared.txt older.txt")
        assert "newer checkpoint #2" in refusal and "/undo 1 --skip-conflicts -- shared.txt older.txt" in refusal, refusal
        assert all(state(p) == value for p, value in baseline.items())

        # A third conflict arrives after the two newer versions have already been excluded.
        # 已排除两个较新版本后，审批期间又出现第三个冲突。
        def change(shown):
            assert "Checkpoint #1" in shown and "older.txt" in shown and "late.txt" in shown, shown
            assert "newer checkpoint #2" in shown and "newer checkpoint #3" in shown, shown
            assert "latest.txt" not in shown and "middle.txt" not in shown, shown
            late.write_bytes(b"user changed this during approval")

        local("/undo 1 --skip-conflicts", reply="undo", during=change)
        assert not older.exists() and late.read_bytes() == b"user changed this during approval"
        assert all(state(p) == baseline[p] for p in (note, shared, middle))
        older.write_bytes(b"user recreated this after undo")
        retained = state(late), state(older), protected

    with chat("--resume") as local:
        assert diff_paths(local("/diff 1")) == {"note.txt", "shared.txt", "late.txt"}
        assert "Undid checkpoint #2" in local("/undo 2", reply="undo")
        assert shared.read_bytes() == b"created\n" and not middle.exists()
        assert state(note) == baseline[note] and diff_paths(local("/diff")) == {"note.txt", "latest.txt"}
        assert not diff_paths(local("/diff 2"))
        local("/undo --skip-conflicts", reply="undo")
        assert note.read_bytes() == original.replace(OLD.encode(), NEW.encode())
        assert diff_paths(local("/diff")) == {"latest.txt"}

    with chat("--resume") as local:
        # The default target cannot silently move past a conflict into the now eligible older files.
        # 默认目标不能越过冲突，自动扩展到已可撤销的较早文件。
        assert "No files to undo" in local("/undo --skip-conflicts")
        local("/undo 1 note.txt shared.txt", reply="undo")
        assert note.read_bytes() == original and not shared.exists()
        assert diff_paths(local("/diff 1")) == {"late.txt"} and diff_paths(local("/diff")) == {"latest.txt"}
    assert (state(late), state(older), state(latest)) == retained


if __name__ == "__main__":
    run_scripted(test_cross_checkpoint_undo)
