"""Shared observations and terminal interactions for checkpoint scenarios.
检查点场景共用的文件状态和终端交互。
"""

from support.approvals import preview
from support.cli import responses_env
from support.responses import MESSAGE, completed
from support.terminal import read_until, send_line

UNDO_PROMPT = "Undo this checkpoint? [undo/N] "


def checkpoint_env(root, server, store=None):
    return responses_env(root, server, TERM="dumb", MINT_HOME=str(store or root / "store"),
                         MINT_MODELS_DEV="off", MINT_PRICE_PER_MTOK="1,0.1,2")


def state(path):
    info = path.stat()
    return info.st_ino, info.st_mode, info.st_mtime_ns, path.read_bytes()


def diff_paths(output):
    return {line[6:] for line in output.splitlines() if line.startswith("+++ b/")}


def edit_turn(master, server, question, edits):
    count = len(server.calls)
    assert not server.replies
    server.replies = [completed(*edits), completed(MESSAGE)]
    send_line(master, question)
    for _ in edits:
        preview(master)
        send_line(master, "yes")
    output = read_until(master)
    assert len(server.calls) == count + 2 and not server.replies, output
    return output


def local_command(master, server, command, reply=None, during=None):
    count = len(server.calls)
    send_line(master, command)
    shown = ""
    if reply is not None:
        shown = read_until(master, UNDO_PROMPT)
        if during:
            during(shown)
        send_line(master, reply)
    output = read_until(master)
    assert len(server.calls) == count, (command, output)
    return shown + output
