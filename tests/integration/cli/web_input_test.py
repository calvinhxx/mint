"""Check web input policy and request counts without an interactive terminal.
在非交互环境验证联网输入策略和请求次数。
"""

import json

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import answer, call, completed
from support.web import EVIDENCE, Page


def test_input(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    home = root / "user"
    home.mkdir()
    config = home / "config.json"
    env = responses_env(root, server, MINT_HOME=str(home), MINT_WEB_ALLOW_LOOPBACK="1", HTTPS_PROXY=base)
    url = base + "/read"
    server.tunnels = []

    def run(*args, replies=(), stdin="", **settings):
        server.pages = []
        result = run_cli(mint, root, server, *args, env=env, extra_env=settings,
                         replies=replies, stdin=stdin)
        assert not server.tunnels and EVIDENCE not in result.stderr + result.stdout
        return result

    ask = json.dumps({"id": "one", "method": "ask", "prompt": url, "expand_mentions": False})
    for mode in ("ask", "off"):
        config.write_text(json.dumps({"web": {"mode": mode}}), encoding="utf-8")
        for flags in ([], ["--json"]):
            denied = run(*flags, stdin=f"Read {url}")
            assert denied.returncode != 0 and "web.mode" in denied.stdout + denied.stderr
            assert not server.pages
        denied = run("--serve", stdin=ask)
        records = [json.loads(line) for line in denied.stdout.splitlines()]
        assert [r["type"] for r in records] == ["ready", "error"] and not server.pages
        assert records[-1]["request_id"] == "one"

    # The launch override is temporary. The saved policy must still apply on the next launch.
    # 启动参数只临时覆盖策略，下次启动仍应使用保存的配置。
    assert run("--web", url, replies=[answer("ok")]).returncode == 0
    assert run(url).returncode != 0 and not server.pages
    config.write_text('{"web":{"mode":"auto"}}', encoding="utf-8")
    for flags in ([], ["--json"]):
        direct = run(*flags, stdin=f"Read {url}", replies=[answer("ok")])
        assert direct.returncode == 0 and server.pages == [("/read", None)]
        assert not any(t["name"] == "web_fetch" for t in server.calls[0][2]["tools"])
    config.unlink()

    # An unpromptable model cannot fetch arbitrary URLs, even if it invents a call.
    # 无法交互审批时，即使模型构造了调用也不能访问任意网址。
    unsolicited = completed(call("unexpected", "web_fetch", url=base + "/other"))
    result = run("gather context", replies=[unsolicited, answer("not available")])
    assert result.returncode == 0 and not server.pages
    assert "Unknown tool" in str(server.calls[1][2]["input"])

    # Inspect the whole batch before the first GET, including local policy and the call limit.
    # 首次 GET 前检查整个批次，包括本地策略和调用次数限制。
    for prompt, settings in [(url, {"MINT_WEB_ALLOW_LOOPBACK": None}),
                             (url + " https://localhost/private", {"MINT_WEB_ALLOW_LOOPBACK": None}),
                             (url + " http://example.org/test", {}),
                             (url + " " + base + "/second", {"MINT_MAX_CALLS": "1"}),
                             (url, {"MINT_MAX_CALLS": "0"})]:
        rejected = run(prompt, **settings)
        assert rejected.returncode != 0 and not server.pages, rejected
    failed = run("--json", base + "/missing")
    assert failed.returncode != 0 and "404" in failed.stdout and server.pages == [("/missing", None)]

    # Verify redirect hops are followed up to 5 hops and re-validated against private hosts.
    # 验证重定向最多跟随 5 跳，且每一跳都会重新校验私网地址拦截规则。
    redir_ok = run("--json", base + "/redir", replies=[answer("ok")])
    assert redir_ok.returncode == 0 and server.pages == [("/redir", None), ("/read", None)], redir_ok
    redir_bad = run("--json", base + "/redir-private")
    assert redir_bad.returncode != 0 and "Blocked private or local" in redir_bad.stdout, redir_bad
    redir_loop = run("--json", base + "/redir-loop")
    assert redir_loop.returncode != 0 and "redirect limit" in redir_loop.stdout, redir_loop

    # All approved evidence arrives in the first paid request, with no model round-trip per link.
    # 所有已批准的证据随第一次计费请求发送，无需每个链接单独推理。
    result = run("--json", f"[doc]({url}) {url}#title {base}/second",
                 replies=[answer("ok")], MINT_MAX_CALLS="2")
    assert result.returncode == 0 and server.pages == [("/read", None), ("/second", None)], result
    events = [json.loads(line) for line in result.stdout.splitlines()]
    assert [e["name"] for e in events if e["type"] == "tool_started"] == ["web_fetch"] * 2
    assert events[-1]["budget"]["requests"] == 1
    body = server.calls[0][2]
    assert body["input"][-1]["content"].count(EVIDENCE) == 2
    assert EVIDENCE not in body["instructions"]
    # Stop locally before inference if even a small source cannot fit in the token budget.
    # 即使很小的来源也无法放入 token 预算时，在本地停止推理。
    too_small = run(url, MINT_TURN_INPUT_TOKENS="100")
    assert too_small.returncode != 0 and server.pages == [("/read", None)]
    ok = run("--serve", stdin=ask, replies=[answer("ok")])
    assert ok.returncode == 0 and server.pages == [("/read", None)]
    assert not any(t["name"] == "web_fetch" for t in server.calls[0][2]["tools"])

    # Neither quoted examples nor text from a local file should trigger a fetch.
    # 引用的示例和本地文件中的链接均不得触发自动读取。
    (root / "note.txt").write_text(url, encoding="utf-8")
    for text in (f"Explain `{url}`", "Inspect @note.txt"):
        local = run(text, replies=[answer("local")])
        assert local.returncode == 0 and not server.pages and url in str(server.calls[0][2]["input"])


if __name__ == "__main__":
    run_scripted(test_input, Page)
