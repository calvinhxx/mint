"""Exercise manual /context compact and /context compact preview in a pseudo-terminal.
在伪终端中验证手动 /context compact 和 /context compact preview。
"""

from functools import partial

from support.cli import responses_env
from support.loopback import run_scripted
from support.responses import answer
from support.terminal import read_until, send_line, terminal, terminal_process


def test_context_compact(mint, root, server):
    server.calls, server.replies = [], []
    env = responses_env(root, server, PATH=str(root), MINT_SUMMARY_USD="0.05")
    args = [mint, "--summary", "semantic"]
    with terminal() as (master, slave), terminal_process(args, root, env, slave) as process:
        until = partial(read_until, master)
        until()
        # With 0 or 1 exchanges, preview and compact send zero model requests.
        # 少于 2 轮问答时，预览和压缩都不发送任何模型请求。
        send_line(master, "/context compact preview")
        assert "Nothing to compact" in until() and not server.calls
        send_line(master, "/context compact")
        assert "Nothing to compact" in until() and not server.calls

        server.replies.append(answer("first-reply-" + "a" * 400))
        send_line(master, "first-question-" + "q" * 400)
        until()
        send_line(master, "/context compact")
        assert "Nothing to compact" in until() and len(server.calls) == 1

        server.replies.append(answer("second-reply"))
        send_line(master, "second-question")
        until()
        assert len(server.calls) == 2

        # Preview with 2 exchanges is strictly local (0 requests).
        # 达到 2 轮问答后的预览完全在本地执行（0 次请求）。
        send_line(master, "/context compact preview")
        preview = until()
        assert "Compact preview  Eligible 1 exchange  Keep 1" in preview, preview
        assert "Semantic summary yes (1 request)" in preview and len(server.calls) == 2

        # Semantic compact sends 1 summary request and charges run budget.
        # 语义压缩发送 1 次摘要请求并计入进程预算。
        server.replies.append(answer("Concise summary of exchange 1."))
        send_line(master, "/context compact")
        compacted = until()
        assert "Compacted 1 exchange  Kept 1" in compacted, compacted
        assert "Semantic summary updated" in compacted, compacted
        assert len(server.calls) == 3

        send_line(master, "/budget")
        budget = until()
        assert "Summaries (included)  Requests 1" in budget, budget

        # Add another exchange in local mode -> 0 extra model requests.
        # 切回 local 模式后再压缩 -> 0 次额外模型请求。
        send_line(master, "/context mode local")
        until()
        server.replies.append(answer("third-reply"))
        send_line(master, "third-question")
        until()
        before = len(server.calls)
        send_line(master, "/context compact")
        local_out = until()
        assert "Compacted 1 exchange  Kept 1" in local_out and len(server.calls) == before
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    exercise_zero_summary_budget(args, root, server)


def exercise_zero_summary_budget(args, root, server):
    with terminal() as (master, slave):
        until = partial(read_until, master)
        env = responses_env(root, server, PATH=str(root), MINT_SUMMARY_USD="0")
        server.calls, server.replies = [], [answer("r1"), answer("r2")]
        with terminal_process(args, root, env, slave) as process:
            until()
            send_line(master, "q1")
            until()
            send_line(master, "q2")
            until()
            send_line(master, "/context compact")
            out = until()
            assert "Compacted 1 exchange  Kept 1" in out and "skipped (budget)" in out, out
            assert len(server.calls) == 2
            send_line(master, "/exit")
            assert process.wait(timeout=5) == 0


if __name__ == "__main__":
    run_scripted(test_context_compact)
