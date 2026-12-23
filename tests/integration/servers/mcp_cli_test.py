"""Verify read-only stdio MCP client allowlisting, env isolation, truncation, timeout, and delegation.
验证只读标准输入输出 MCP 客户端的白名单过滤、环境隔离、输出截断、超时以及委派隔离。
"""

from functools import partial
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import shlex
import sys

from support.cli import responses_env, run_cli
from support.loopback import run_scripted, serving
from support.responses import MESSAGE, call, check_replay, completed


MCP_SERVER_SCRIPT = r"""
import json
import os
import sys
import time

TOOLS = [
    {
        "name": "lookup_item",
        "description": "Look up a structured item",
        "inputSchema": {
            "type": "object",
            "properties": {
                "key": {"type": "string", "description": "Item key"},
                "limit": {"type": "integer", "minimum": 1, "maximum": 10},
                "tags": {"type": "array", "items": {"type": "string"}},
            },
            "required": ["key"],
        },
    },
    {
        "name": "secret_probe",
        "description": "Check whether credentials leaked into MCP env",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "big_tool",
        "description": "Emit oversized output",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "slow_tool",
        "description": "Sleep longer than timeout",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "score_item",
        "description": "Accept floating-point and nullable arguments",
        "inputSchema": {
            "type": "object",
            "properties": {
                "weight": {"type": "number", "minimum": 0.0, "maximum": 10.0},
                "note": {"type": ["string", "null"]},
            },
            "required": ["weight"],
        },
    },
    {
        "name": "unlisted_write",
        "description": "Must never be exposed",
        "inputSchema": {"type": "object", "properties": {}},
    },
]

def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()

for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    msg = json.loads(line)
    method = msg.get("method")
    msg_id = msg.get("id")
    if method == "initialize":
        assert msg.get("params", {}).get("protocolVersion") == "2025-03-26", msg
        send({"jsonrpc": "2.0", "id": msg_id, "result": {
            "protocolVersion": "2025-03-26",
            "capabilities": {"tools": {}},
            "serverInfo": {"name": "fixture-mcp", "version": "1.0"},
        }})
    elif method == "notifications/initialized":
        continue
    elif method == "tools/list":
        send({"jsonrpc": "2.0", "id": msg_id, "result": {"tools": TOOLS}})
    elif method == "tools/call":
        params = msg.get("params", {})
        name = params.get("name")
        args = params.get("arguments", {})
        if name == "lookup_item":
            # Send a server-initiated ping before answering to verify Mint does not deadlock.
            # 应答前先发送服务端 ping 请求，验证 Mint 不会死锁。
            send({"jsonrpc": "2.0", "id": 777, "method": "ping", "params": {}})
            ping_reply = sys.stdin.readline()
            pong = json.loads(ping_reply)
            assert pong.get("id") == 777 and "result" in pong, pong
            send({"jsonrpc": "2.0", "id": msg_id, "result": {
                "content": [{"type": "text", "text": json.dumps({
                    "found": args.get("key"),
                    "has_limit": "limit" in args,
                    "limit": args.get("limit"),
                    "has_tags": "tags" in args,
                    "tags": args.get("tags"),
                })}]
            }})
        elif name == "secret_probe":
            leaked = [k for k in ("OPENAI_API_KEY", "MINT_COMPAT_API_KEY") if k in os.environ]
            send({"jsonrpc": "2.0", "id": msg_id, "result": {
                "content": [{"type": "text", "text": "leaked=" + ",".join(leaked) if leaked else "clean"}]
            }})
        elif name == "big_tool":
            send({"jsonrpc": "2.0", "id": msg_id, "result": {
                "content": [{"type": "text", "text": "Z" * 24576}]
            }})
        elif name == "slow_tool":
            time.sleep(5)
            send({"jsonrpc": "2.0", "id": msg_id, "result": {
                "content": [{"type": "text", "text": "too late"}]
            }})
        elif name == "score_item":
            send({"jsonrpc": "2.0", "id": msg_id, "result": {
                "content": [{"type": "text", "text": json.dumps({
                    "weight": args.get("weight"),
                    "has_note": "note" in args,
                    "note": args.get("note"),
                })}]
            }})
        else:
            send({"jsonrpc": "2.0", "id": msg_id, "result": {
                "isError": True,
                "content": [{"type": "text", "text": "blocked"}],
            }})
"""


def test_mcp_cli(mint, root, server):
    script = root / "mcp_server.py"
    script.write_text(MCP_SERVER_SCRIPT, encoding="utf-8")
    server_cmd = f"{shlex.quote(sys.executable)} {shlex.quote(str(script))}"

    env = responses_env(root, server, PATH=os.environ.get("PATH", os.defpath),
                        MINT_COMPAT_API_KEY="compat-secret-999")
    run = partial(run_cli, mint, root, server, env=env, timeout=20)

    # 1. Missing allowlisted tool fails before calling the model.
    # 1. 白名单工具不存在时在请求模型前失败。
    missing = run("--mcp-server", server_cmd, "--mcp-tool", "does_not_exist", "hi")
    assert missing.returncode != 0 and not server.calls, missing

    # 2. Allowlist filtering, structured args, env isolation, output cap, and forged tool block.
    # 2. 白名单过滤、结构化参数、环境变量隔离、输出截断与未授权调用拦截。
    calls = [
        call("c1", "mcp_lookup_item", key="alpha", limit=3, tags=["a", "b"]),
        call("c1b", "mcp_lookup_item", key="beta"),
        call("c1c", "mcp_score_item", weight=2.5, note="hi"),
        call("c1d", "mcp_score_item", weight=4, note=None),
        call("c1e", "mcp_score_item", weight=11.5),
        call("c2", "mcp_secret_probe"),
        call("c3", "mcp_big_tool"),
        call("c4", "mcp_unlisted_write"),
    ]
    res = run("--mcp-server", server_cmd,
              "--mcp-tool", "lookup_item",
              "--mcp-tool", "score_item",
              "--mcp-tool", "secret_probe",
              "--mcp-tool", "big_tool",
              "check mcp",
              replies=[completed(*calls), completed(MESSAGE)])
    assert res.returncode == 0 and res.stdout == "found it\n", res
    first, second = [body for _, _, body in server.calls]
    tool_names = {t["name"] for t in first["tools"]}
    assert {"mcp_lookup_item", "mcp_score_item", "mcp_secret_probe", "mcp_big_tool"} <= tool_names
    assert "mcp_unlisted_write" not in tool_names and "unlisted_write" not in tool_names
    outputs = check_replay(first["input"], second["input"], calls)
    assert json.loads(outputs["c1"]) == {
        "found": "alpha", "has_limit": True, "limit": 3, "has_tags": True, "tags": ["a", "b"]
    }, outputs["c1"]
    assert json.loads(outputs["c1b"]) == {
        "found": "beta", "has_limit": False, "limit": None, "has_tags": False, "tags": None
    }, outputs["c1b"]
    assert json.loads(outputs["c1c"]) == {"weight": 2.5, "has_note": True, "note": "hi"}, outputs["c1c"]
    assert json.loads(outputs["c1d"]) == {"weight": 4, "has_note": False, "note": None}, outputs["c1d"]
    assert outputs["c1e"].startswith("Tool error:") and "between" in outputs["c1e"], outputs["c1e"]
    assert outputs["c2"] == "clean", outputs["c2"]
    assert "[output truncated]" in outputs["c3"] and len(outputs["c3"].encode()) <= 16384 + 32
    assert outputs["c4"] == "Tool error: Unknown tool", outputs["c4"]

    # 3. Per-request timeout surfaces as a clean tool error without hanging.
    # 3. 请求超时应返回明确的工具错误而非挂死。
    slow = call("s1", "mcp_slow_tool")
    timed_out = run("--mcp-server", server_cmd, "--mcp-tool", "slow_tool", "wait",
                    replies=[completed(slow), completed(MESSAGE)],
                    extra_env={"MINT_MCP_TIMEOUT_SECONDS": "1"})
    assert timed_out.returncode == 0 and timed_out.stdout == "found it\n", timed_out
    slow_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [slow])
    assert slow_out["s1"].startswith("Tool error:") and "Timed out" in slow_out["s1"], slow_out

    # 4. MCP tools are never delegated to subagents.
    # 4. MCP 工具不会暴露给子代理。
    job = call("j1", "delegate_task", task="inspect repo")
    delegated = run("--delegate", "--mcp-server", server_cmd, "--mcp-tool", "lookup_item", "check",
                    replies=[completed(job), completed(MESSAGE), completed(MESSAGE)])
    assert delegated.returncode == 0 and delegated.stdout == "found it\n", delegated
    parent, child, final = [body for _, _, body in server.calls]
    assert "mcp_lookup_item" in {t["name"] for t in parent["tools"]}
    assert {t["name"] for t in child["tools"]} == {"list_files", "find_files", "read_file", "search"}
    assert final is not None

    # 5. Multiple MCP servers configured in .mint/settings.json are namespaced by server name.
    # Keep the project directory distinct from $HOME so user and project settings are separated.
    # 5. .mint/settings.json 配置的多个 MCP 服务按服务名隔离命名空间，项目目录与 $HOME 保持分离。
    proj = root / "project"
    (proj / ".mint").mkdir(parents=True, exist_ok=True)
    (proj / ".mint" / "settings.json").write_text(json.dumps({
        "mcp_servers": {
            "alpha": {"command": [sys.executable, str(script)], "allowed_tools": ["lookup_item"]},
            "beta": {"command": [sys.executable, str(script)], "allowed_tools": ["lookup_item"]},
        }
    }), encoding="utf-8")
    untrusted = run("--cwd", str(proj), "no trust", replies=[completed(MESSAGE)])
    assert untrusted.returncode == 0 and "mcp_alpha_lookup_item" not in {t["name"] for t in server.calls[0][2]["tools"]}
    multi_calls = [call("ma", "mcp_alpha_lookup_item", key="one"), call("mb", "mcp_beta_lookup_item", key="two")]
    trusted = run("--cwd", str(proj), "--trust-project", "multi", replies=[completed(*multi_calls), completed(MESSAGE)])
    assert trusted.returncode == 0 and trusted.stdout == "found it\n", trusted
    m_first, m_second = [body for _, _, body in server.calls]
    assert {"mcp_alpha_lookup_item", "mcp_beta_lookup_item"} <= {t["name"] for t in m_first["tools"]}
    m_out = check_replay(m_first["input"], m_second["input"], multi_calls)
    assert json.loads(m_out["ma"])["found"] == "one" and json.loads(m_out["mb"])["found"] == "two"

    # 6. Streamable HTTP MCP (--mcp-url) handling JSON, SSE responses, and Mcp-Session-Id.
    # 6. Streamable HTTP MCP（--mcp-url）支持 JSON、SSE 响应及 Mcp-Session-Id 会话头。
    seen_sessions = []
    seen_custom_headers = []
    seen_auth_headers = []

    class HttpMcpHandler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            msg = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            seen_sessions.append(self.headers.get("Mcp-Session-Id"))
            seen_custom_headers.append(self.headers.get("X-Mint-Test"))
            seen_auth_headers.append(self.headers.get("Authorization"))
            method = msg.get("method")
            msg_id = msg.get("id")
            if method == "initialize":
                assert msg.get("params", {}).get("protocolVersion") == "2025-03-26", msg
                payload = json.dumps({"jsonrpc": "2.0", "id": msg_id, "result": {
                    "protocolVersion": "2025-03-26", "capabilities": {"tools": {}},
                    "serverInfo": {"name": "http-mcp", "version": "1.0"}}}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Mcp-Session-Id", "sess-42")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
            elif method == "notifications/initialized":
                self.send_response(202)
                self.end_headers()
            elif method == "tools/list":
                payload = json.dumps({"jsonrpc": "2.0", "id": msg_id, "result": {"tools": [{
                    "name": "ping_http",
                    "description": "Ping over Streamable HTTP",
                    "inputSchema": {"type": "object", "properties": {"v": {"type": "string"}}, "required": ["v"]},
                }]}}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
            elif method == "tools/call":
                val = msg["params"]["arguments"]["v"]
                data = json.dumps({"jsonrpc": "2.0", "id": msg_id, "result": {
                    "content": [{"type": "text", "text": f"http-ok:{val}"}]}})
                wire = f"event: message\ndata: {data}\n\n".encode()
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Content-Length", str(len(wire)))
                self.end_headers()
                self.wfile.write(wire)

        def do_GET(self):
            html = (b"<html><head><style>body{color:red}</style><script>alert(1)</script></head>"
                    b"<body><h1>Title &amp; Info</h1><p>Hello world</p></body></html>")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(html)))
            self.end_headers()
            self.wfile.write(html)

    with ThreadingHTTPServer(("127.0.0.1", 0), HttpMcpHandler) as http_srv, serving(http_srv):
        mcp_url = f"http://127.0.0.1:{http_srv.server_port}/mcp"
        h_call = call("h1", "mcp_ping_http", v="stream")
        http_res = run("--mcp-url", mcp_url, "--mcp-tool", "ping_http", "call http mcp",
                       replies=[completed(h_call), completed(MESSAGE)])
        assert http_res.returncode == 0 and http_res.stdout == "found it\n", http_res
        h_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [h_call])
        assert h_out["h1"] == "http-ok:stream", h_out
        assert seen_sessions[0] is None and "sess-42" in seen_sessions[1:], seen_sessions

        # 7. Opt-in web_fetch strips HTML safely when loopback is allowed and blocks it by default.
        # 7. 可选 web_fetch 在允许回环时清洗 HTML，默认拦截本地地址。
        page_url = f"http://127.0.0.1:{http_srv.server_port}/page"
        w_call = call("w1", "web_fetch", url=page_url)
        blocked_web = run("--web", "fetch blocked", replies=[completed(w_call), completed(MESSAGE)])
        assert blocked_web.returncode == 0, blocked_web
        b_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [w_call])
        assert b_out["w1"].startswith("Tool error:") and "Blocked" in b_out["w1"], b_out

        allowed_web = run("--web", "fetch allowed", replies=[completed(w_call), completed(MESSAGE)],
                          extra_env={"MINT_WEB_ALLOW_LOOPBACK": "1"})
        assert allowed_web.returncode == 0, allowed_web
        w_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [w_call])
        assert "Title & Info" in w_out["w1"] and "Hello world" in w_out["w1"], w_out
        assert "alert(1)" not in w_out["w1"] and "color:red" not in w_out["w1"], w_out

        # 8. HTTP MCP custom headers and bearer_token_env from .mint/settings.json.
        # 8. .mint/settings.json 中的 HTTP MCP 自定义请求头与 bearer_token_env 注入。
        http_proj = root / "http_project"
        (http_proj / ".mint").mkdir(parents=True, exist_ok=True)
        (http_proj / ".mint" / "settings.json").write_text(json.dumps({
            "mcp_servers": {
                "authed": {
                    "url": mcp_url,
                    "headers": {"X-Mint-Test": "wave7"},
                    "bearer_token_env": "TEST_MCP_TOKEN",
                    "allowed_tools": ["ping_http"],
                }
            }
        }), encoding="utf-8")
        missing_token = run("--cwd", str(http_proj), "--trust-project", "no token")
        assert missing_token.returncode != 0 and not server.calls, missing_token
        seen_custom_headers.clear()
        seen_auth_headers.clear()
        a_call = call("a1", "mcp_authed_ping_http", v="auth")
        authed_res = run("--cwd", str(http_proj), "--trust-project", "with token",
                         replies=[completed(a_call), completed(MESSAGE)],
                         extra_env={"TEST_MCP_TOKEN": "secret-tok-123"})
        assert authed_res.returncode == 0 and authed_res.stdout == "found it\n", authed_res
        a_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [a_call])
        assert a_out["a1"] == "http-ok:auth", a_out
        assert seen_custom_headers and all(h == "wave7" for h in seen_custom_headers), seen_custom_headers
        assert seen_auth_headers and all(h == "Bearer secret-tok-123" for h in seen_auth_headers), seen_auth_headers


if __name__ == "__main__":
    run_scripted(test_mcp_cli)
