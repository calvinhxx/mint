"""Exercise Streamable HTTP MCP and web fetching on a loopback server without a shell.
无需 Shell，通过回环服务器验证流式 HTTP MCP 和网页读取。
"""

from functools import partial
from http.server import BaseHTTPRequestHandler
import json

from support.cli import responses_env, run_cli
from support.loopback import ThreadingHTTPServer, run_scripted, serving
from support.responses import MESSAGE, call, check_replay, completed


def test_mcp_http_cli(mint, root, server):
    run = partial(run_cli, mint, root, server, env=responses_env(root, server), timeout=20)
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

        # Opt-in web_fetch strips HTML safely when loopback is allowed and blocks it by default.
        # 可选 web_fetch 在允许回环时清洗 HTML，默认拦截本地地址。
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

        # HTTP MCP custom headers and bearer_token_env from .mint/settings.json.
        # .mint/settings.json 中的 HTTP MCP 自定义请求头与 bearer_token_env 注入。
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
    run_scripted(test_mcp_http_cli)
