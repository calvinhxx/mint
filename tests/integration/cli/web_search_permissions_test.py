"""Check exact-query search approvals in an interactive terminal.
在交互终端验证搜索授权仅对确切的查询生效。
"""

from cli.web_search_test import EVIDENCE, QUERY, SearchPage, outputs, queries, search_calls, search_env
from support.approvals import approval_process
from support.loopback import Endpoint, run_scripted
from support.responses import answer
from support.terminal import read_until, send_line


def test_permissions(mint, root, model, search):
    env = search_env(root, model, search)
    config = root / ".mint" / "config.json"
    config.parent.mkdir()

    def ask(query, decision):
        before = len(model.calls)
        previous = queries(search)
        model.replies = [search_calls(query), answer("done")]
        send_line(master, "Look up the official docs")
        if decision is not None:
            preview = read_until(master, "[y/a/N] ")
            assert query in preview and "exa" in preview.lower(), preview
            assert len(model.calls) == before + 1 and queries(search) == previous
            send_line(master, decision)
        shown = read_until(master)
        assert len(model.calls) == before + 2 and not model.replies, shown
        assert any(t["name"] == "web_search" for t in model.calls[before][2]["tools"])
        allowed = decision not in ("", "n")
        assert queries(search) == previous + ([query] if allowed else []), shown
        output, = outputs(model)
        assert (EVIDENCE in output) == allowed

    # Only a session grant may skip the next prompt. It cannot authorize a different query.
    # 只有会话授权可跳过下次确认，且不能用于其他查询。
    with approval_process([mint], root, env) as (master, process):
        assert "web=auto" in read_until(master)
        ask(QUERY, "n")
        send_line(master, "/budget")
        assert "Web search  0/2" in read_until(master)
        ask(QUERY, "y")
        send_line(master, "/usage")
        assert "Web search  1/2" in read_until(master)
        ask(QUERY, "")
        ask(QUERY, "a")
        ask(QUERY, None)
        ask(QUERY + " examples", "n")
        send_line(master, "/permissions reset")
        read_until(master)
        ask(QUERY, "n")
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    config.write_text('{"web":{"mode":"ask"}}', encoding="utf-8")
    with approval_process([mint], root, env) as (master, process):
        assert "web=ask" in read_until(master)
        ask(QUERY, "y")
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # Even a fabricated tool call cannot reach the search provider in off mode.
    # 关闭模式下，即使模型捏造工具调用也不能访问搜索服务。
    config.write_text('{"web":{"mode":"off"}}', encoding="utf-8")
    with approval_process([mint], root, env) as (master, process):
        assert "web=off" in read_until(master)
        before = queries(search)
        model.replies = [search_calls(QUERY), answer("not available")]
        send_line(master, "Look up the official docs")
        read_until(master)
        assert not model.replies and queries(search) == before
        assert all(t["name"] != "web_search" for t in model.calls[-2][2]["tools"])
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0


if __name__ == "__main__":
    run_scripted(test_permissions, Endpoint, SearchPage)
