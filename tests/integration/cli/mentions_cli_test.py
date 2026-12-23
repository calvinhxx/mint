"""Verify @path[:start-end] mention expansion and security boundaries.
验证 @path[:start-end] 文件引用展开与安全边界。
"""

from functools import partial

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import answer


def test_mentions_cli(mint, root, server):
    (root / "note.txt").write_text("line1\nline2\nline3\n", encoding="utf-8")
    (root / ".env").write_text("secret\n", encoding="utf-8")
    env = responses_env(root, server, MINT_PRICE_PER_MTOK="0,0,0")
    run = partial(run_cli, mint, root, server, env=env)

    # Range mention injects only the requested lines.
    # 行区间引用只注入指定行内容。
    res = run("inspect @note.txt:2-3", replies=[answer("done")])
    assert res.returncode == 0 and res.stdout == "done\n", res.stderr
    sent = server.calls[0][2]["input"][0]["content"]
    assert "2: line2\n3: line3\n" in sent and "1: line1" not in sent, sent

    # Bare @word and prose @name:tokens are left untouched.
    # 不含路径或行号的 @word 以及 @name:token 普通文本保持原样。
    plain = run("ping @alice: check @std:vector and @pkg:foo", replies=[answer("ok")])
    assert plain.returncode == 0
    assert server.calls[0][2]["input"][0]["content"] == "ping @alice: check @std:vector and @pkg:foo"

    # Unsafe or invalid mentions fail locally with zero requests.
    # 非法或越界引用在本地拦截，发出 0 次请求。
    for bad in ("read @../escape.txt", "read @.env", "read @missing.txt", "read @note.txt:3-1"):
        err = run(bad)
        assert err.returncode != 0 and not server.calls, (bad, err)


if __name__ == "__main__":
    run_scripted(test_mentions_cli)
