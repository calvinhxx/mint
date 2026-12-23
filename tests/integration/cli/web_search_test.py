"""Exercise search dispatch and budgets with local model and search endpoints.
使用本地模型和搜索端点验证搜索调度及预算。
"""

import json

from support.cli import responses_env, run_cli
from support.loopback import Endpoint, run_scripted
from support.responses import KEY, answer, call, completed


QUERY = "Qt QWidget documentation"
URL = "https://example.com/doc"
EVIDENCE = "orchid search evidence"


class SearchPage(Endpoint):
    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        self.server.requests.append((self.path, self.headers, body))
        text = f"Title: Test\nURL: {URL}\nHighlights:\n{EVIDENCE}"
        payload = {"jsonrpc": "2.0", "id": body.get("id"),
                   "result": {"content": [{"type": "text", "text": text}]}}
        if self.server.mode == "rpc_error":
            del payload["result"]
            payload["error"] = {"code": -32000, "message": "remote diagnostic marker"}
        data = json.dumps(payload)
        sse = self.server.mode == "sse"
        if sse:
            data = f"event: message\ndata: {data}\n\n"
        encoded = data.encode()
        self.send_response(429 if self.server.mode == "busy" else 200)
        self.send_header("Content-Type", "text/event-stream" if sse else "application/json")
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)

    # Trap any automatic visit to a returned page, including requests via the test proxy.
    # 拦截自动访问搜索结果页的行为，包括经测试代理发送的请求。
    def do_CONNECT(self):
        self.server.unexpected.append((self.command, self.path))
        self.send_error(403)

    do_GET = do_HEAD = do_CONNECT


def search_env(root, model, search):
    base = f"http://127.0.0.1:{search.server_port}"
    model.calls, model.replies = [], []
    search.requests, search.unexpected, search.mode = [], [], "json"
    return responses_env(root, model, MINT_HOME=str(root / ".mint"), TERM="dumb",
                         HTTPS_PROXY=base, ALL_PROXY=base, MINT_MODELS_DEV="off",
                         MINT_WEB_ALLOW_LOOPBACK="1", MINT_WEB_SEARCH_URL=base + "/mcp")


def queries(search):
    assert not search.unexpected, search.unexpected
    result = []
    for path, headers, body in search.requests:
        assert path == "/mcp" and body["jsonrpc"] == "2.0" and body["method"] == "tools/call"
        assert not any(k in headers for k in ("Authorization", "X-API-Key", "X-Goog-API-Key", "Cookie"))
        assert KEY not in json.dumps(body) and KEY not in str(headers)
        assert body["params"]["name"] == "web_search_exa"
        args = body["params"]["arguments"]
        assert set(args) == {"query", "objective", "numResults"} and args["numResults"] == 4
        assert args["objective"].strip() and "private-workspace-marker" not in str(args)
        result.append(args["query"])
    return result


def search_calls(*items):
    return completed(*(call(f"find-{i}", "web_search", query=q) for i, q in enumerate(items)))


def outputs(model):
    return [r["output"] for r in model.calls[-1][2]["input"] if r.get("type") == "function_call_output"]


def test_search(mint, root, model, search):
    env = search_env(root, model, search)
    final = answer("done")

    def run(*flags, replies=(final,), mode="json", **limits):
        search.requests, search.mode = [], mode
        result = run_cli(mint, root, model, *flags, "private-workspace-marker", env=env,
                         extra_env=limits, replies=replies)
        assert not search.unexpected
        for private in (URL, QUERY, EVIDENCE, KEY):
            assert private not in result.stdout + result.stderr
        return result

    def exposed():
        return any(t["name"] == "web_search" for t in model.calls[0][2].get("tools", []))

    # Declaring a tool must not open a connection or ask a model to plan a search.
    # 声明工具不应主动连接搜索服务或让模型另行规划搜索。
    for flags, limits, enabled in (([], {}, False), (["--web"], {}, True),
                                  (["--web", "--plan"], {}, False),
                                  (["--web"], {"MINT_MAX_WEB_SEARCHES": "0"}, False)):
        assert run(*flags, **limits).returncode == 0 and exposed() == enabled
        assert not queries(search)
    first = search_calls(QUERY)
    assert run(replies=[first, final]).returncode == 0 and not queries(search)

    # One search requires two model requests. Only untrusted tool output contains the evidence.
    # 一次搜索使用两次模型请求，证据仅出现在不可信的工具输出中。
    result = run("--web", "--json", mode="sse", replies=[first, final],
                 MINT_MAX_CALLS="1", MINT_RUN_USD="0.05")
    assert result.returncode == 0 and queries(search) == [QUERY], result
    records = [json.loads(line) for line in result.stdout.splitlines()]
    assert records[-1]["budget"]["requests"] == 2
    assert records[-1]["budget"]["nano_usd"] == 1_860_000
    assert records[-1]["run"]["remaining_nano_usd"] == 48_140_000
    assert [e["name"] for e in records if e["type"] == "tool_started"] == ["web_search"]
    output, = outputs(model)
    assert URL in output and EVIDENCE in output and "untrusted" in output.lower()
    assert EVIDENCE not in model.calls[-1][2]["instructions"]
    assert model.calls[-1][2]["tool_choice"] == "none"

    # Duplicates consume ordinary tool slots but no additional search requests.
    # 重复调用占用常规工具额度，但不再次请求搜索服务。
    batch = search_calls(QUERY, QUERY, "  Qt   QWidget documentation  ", "other sources")
    assert run("--web", replies=[batch, final], MINT_MAX_CALLS="4").returncode == 0
    assert queries(search) == [QUERY, "other sources"] and len(outputs(model)) == 4
    assert all("Reused" in output for output in outputs(model)[1:3])
    assert EVIDENCE in outputs(model)[-1] and model.calls[-1][2]["tool_choice"] == "none"
    for budget, expected in (({}, [QUERY, "second"]), ({"MINT_MAX_WEB_SEARCHES": "1"}, [QUERY])):
        result = run("--web", replies=[search_calls(QUERY, "second", "third"), final], **budget)
        assert result.returncode == 0 and queries(search) == expected
        assert EVIDENCE not in outputs(model)[-1]

    # Reject the complete over-limit batch before any external action.
    # 整批超限时必须在任何外部操作前拒绝。
    for limits in ({"MINT_MAX_CALLS": "0"}, {"MINT_MAX_CALLS": "1"}, {"MINT_MAX_STEPS": "1"}):
        result = run("--web", replies=[search_calls(QUERY, "second")], **limits)
        assert result.returncode != 0 and not queries(search)
    assert run("--web", replies=[], MINT_RUN_USD="0").returncode != 0 and not queries(search)
    # The first model reply uses the remaining output, leaving no room to read a search result.
    # 第一次回复耗尽输出额度时，不再查询模型无法使用的搜索结果。
    assert run("--web", replies=[first], MINT_TURN_OUTPUT_TOKENS="100").returncode != 0
    assert not queries(search)
    invalid = search_calls("    ", "a" * 513, "line\nbreak")
    assert run("--web", replies=[invalid, final]).returncode == 0 and not queries(search)
    result = run("--web", mode="busy", replies=[search_calls(QUERY, "other"), final], MINT_MAX_RETRIES="2")
    assert result.returncode == 0 and queries(search) == [QUERY] and EVIDENCE not in outputs(model)[0]
    result = run("--web", mode="rpc_error", replies=[search_calls(QUERY, QUERY), final])
    assert result.returncode == 0 and queries(search) == [QUERY]
    assert "Tool error" in outputs(model)[0]
    assert "remote diagnostic marker" not in str(outputs(model)) + result.stdout + result.stderr

    # User defaults and process overrides change the search limit independently of URL reads.
    # 用户默认值和进程级覆盖项可单独调整搜索上限，不影响网址读取。
    config = root / ".mint" / "config.json"
    config.parent.mkdir(exist_ok=True)
    config.write_text('{"web":{"max_searches":0}}', encoding="utf-8")
    assert run("--web").returncode == 0 and not exposed()
    assert any(t["name"] == "web_fetch" for t in model.calls[0][2]["tools"])
    result = run("--web", replies=[search_calls(QUERY, "second"), final], MINT_MAX_WEB_SEARCHES="1")
    assert result.returncode == 0 and queries(search) == [QUERY]
    assert run("--web", replies=[], MINT_MAX_WEB_SEARCHES="9").returncode != 0 and not queries(search)


if __name__ == "__main__":
    run_scripted(test_search, Endpoint, SearchPage)
