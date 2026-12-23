"""Exercise URL approvals with a real terminal and a local web page and model.
通过真实终端、本地网页与模拟模型验证网址授权流程。
"""

from support.approvals import approval_process
from support.cli import responses_env
from support.loopback import run_scripted
from support.responses import answer, call, completed
from support.terminal import read_until, send_line
from support.web import EVIDENCE, Page


PROMPT = "Fetch these links? [y/a/N] "


def test_web_permissions(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    home = root / ".mint"
    home.mkdir()
    config = home / "config.json"
    env = responses_env(root, server, TERM="dumb", MINT_MODELS_DEV="off", MINT_HOME=str(home),
                        MINT_WEB_ALLOW_LOOPBACK="1", HTTPS_PROXY=base)
    server.calls, server.replies, server.pages, server.tunnels = [], [], [], []

    def counts():
        return len(server.pages), len(server.calls)

    def local(line):
        before = counts()
        send_line(master, line)
        output = read_until(master)
        assert counts() == before, output
        return output

    def ask(path, decision=None):
        before, requests = counts()
        declined = decision in ("n", "")
        success = not declined and path != "/missing"
        server.replies = [answer("ok")] if success else []
        send_line(master, f"Summarize {base}{path}")
        if decision is not None:
            preview = read_until(master, PROMPT)
            assert base + path in preview and counts() == (before, requests), preview
            send_line(master, decision)
        shown = read_until(master)
        assert len(server.calls) == requests + int(success) and not server.replies, shown
        assert server.pages[before:] == ([] if declined else [(path, None)]), shown
        if success:
            assert "[input] web_fetch" in shown, shown
            body = server.calls[-1][2]
            assert any(t.get("name") == "web_fetch" for t in body.get("tools", []))
            # Evidence belongs only to the current user input, never to system policy or saved history.
            # 网页证据只属于本轮用户输入，不应混入系统规则或已保存的历史。
            assert EVIDENCE not in body["instructions"]
            supplied = [m for m in body["input"] if EVIDENCE in str(m)]
            assert len(supplied) == 1 and supplied[0]["role"] == "user", supplied

    def model_reads(*items):
        # Keep the requested URLs out of the user message. Every target comes from the fake model.
        # 用户消息不含链接，所有目标地址均由模拟模型指定。
        before, requests = counts()
        calls = [call(f"url{i}", "web_fetch", url=base + path) for i, (path, _) in enumerate(items)]
        server.replies = [completed(*calls), answer("done")]
        send_line(master, "Look up the details")
        expected = []
        for path, decision in items:
            if decision not in (None, "already-denied"):
                preview = read_until(master, PROMPT)
                assert base + path in preview and len(server.calls) == requests + 1, preview
                assert "Model request" in preview
                assert server.pages[before:] == expected
                send_line(master, decision)
            if decision not in ("", "n", "already-denied"):
                expected.append((path, None))
        shown = read_until(master)
        assert len(server.calls) == requests + 2 and not server.replies, shown
        assert server.pages[before:] == expected, shown
        assert any(t.get("name") == "web_fetch" for t in server.calls[requests][2]["tools"])
        results = [r for r in server.calls[-1][2]["input"] if r.get("type") == "function_call_output"]
        assert [r["call_id"] for r in results] == [c["call_id"] for c in calls]
        for result, (_, decision) in zip(results, items):
            if decision in ("", "n", "already-denied"):
                assert "Tool error:" in result["output"] and EVIDENCE not in result["output"]
            else:
                assert EVIDENCE in result["output"]

    config.write_text('{"web":{"mode":"ask"}}', encoding="utf-8")
    with approval_process([mint], root, env) as (master, process):
        assert "web=ask" in read_until(master)
        for command in ("/status", "/permissions"):
            assert "web=ask" in local(command)

        send_line(master, "https://github.com/calvinhxx/Fluent-Qt这是一个什么项目")
        preview = read_until(master, PROMPT)
        assert "raw.githubusercontent.com/calvinhxx/Fluent-Qt/HEAD/README.md" in preview, preview
        send_line(master, "n")
        read_until(master)
        assert not server.tunnels and counts() == (0, 0)

        ask("/page", "")
        ask("/missing", "y")
        ask("/page", "y")
        ask("/page", "n")
        ask("/page", "a")
        ask("/page")
        assert "web=ask (1 granted)" in local("/status")
        ask("/other", "n")
        local("/permissions reset")
        ask("/page", "a")
        local("/save web")
        saved, = (root / ".mint" / "sessions").rglob("*.json")
        assert EVIDENCE not in saved.read_text(encoding="utf-8")
        local("/fork web-copy")
        ask("/page", "n")
        ask("/page", "a")
        local("/resume web")
        ask("/page", "n")
        ask("/page", "a")
        local("/new")
        ask("/page", "n")
        model_reads(("/chosen", "y"))
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # Auto accepts user links without granting future model requests even to the same URL.
    # 自动模式直接读取用户提供的链接，不自动授权模型后续访问同一地址。
    config.unlink()
    with approval_process([mint], root, env) as (master, process):
        assert "web=auto" in read_until(master)
        assert "web=auto" in local("/permissions")
        ask("/page")
        model_reads(("/page", "n"), ("/page", "already-denied"), ("/other", "y"))
        model_reads(("/page", "y"))
        model_reads(("/other", ""))
        model_reads(("/chosen", "a"))
        assert "web=auto (1 granted)" in local("/status")
        assert "Approved links  1" in local("/permissions")
        model_reads(("/chosen", None))
        model_reads(("/chosen?extra=1", "n"))
        local("/permissions reset")
        model_reads(("/chosen", "n"))
        model_reads(("/chosen", "a"))
        local("/new")
        model_reads(("/chosen", "n"))
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # Off rejects a link locally and omits the tool even for ordinary interactive prompts.
    # 关闭模式在本地拒绝链接，普通交互问题也不会向模型提供联网工具。
    config.write_text('{"web":{"mode":"off"}}', encoding="utf-8")
    with approval_process([mint], root, env) as (master, process):
        assert "web=off" in read_until(master)
        assert "web=off" in local("/status")
        local(f"Read {base}/page")
        before, requests = counts()
        server.replies = [answer("ok")]
        send_line(master, "hello")
        read_until(master)
        assert counts() == (before, requests + 1)
        assert all(t.get("name") != "web_fetch" for t in server.calls[-1][2]["tools"])
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # The explicit launch flag can override a saved mode for this process only.
    # 启动参数仅在当前进程内覆盖已保存的联网模式。
    with approval_process([mint, "--web"], root, env) as (master, process):
        assert "web=on" in read_until(master)
        assert "web=on" in local("/status")
        ask("/page")
        model_reads(("/model", None))
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    assert config.read_text(encoding="utf-8") == '{"web":{"mode":"off"}}'
    assert not server.tunnels


if __name__ == "__main__":
    run_scripted(test_web_permissions, Page)
