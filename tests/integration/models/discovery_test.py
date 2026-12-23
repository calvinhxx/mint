"""Discover models from scripted catalogs without issuing inference requests.
通过本地模拟目录发现模型，确保不会触发推理请求。
"""

from http.server import BaseHTTPRequestHandler
import json
import re
import subprocess
from urllib.parse import quote

from support.cli import isolated_env
from support.loopback import run_scripted
from support.responses import KEY

PAGE_LIMIT = 2 * 1024 * 1024


class Catalog(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        self.server.calls.append((self.command, self.path, self.headers))
        reply = self.server.replies.pop(0) if self.server.replies else (400, {})
        status, body = reply if isinstance(reply, tuple) else (200, reply)
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(status)
        if status == 307:
            self.send_header("Location", self.server.redirect)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        try:
            self.wfile.write(data)
        except ConnectionError:
            if len(data) <= PAGE_LIMIT:
                raise

    do_POST = do_HEAD = do_CONNECT = do_GET


def test_discovery(mint, root, server, other):
    base = f"http://127.0.0.1:{server.server_port}"
    redirect = f"http://127.0.0.1:{other.server_port}/private-redirect"
    server.redirect = redirect
    other.replies = []
    env = isolated_env(root, OPENAI_BASE_URL=base + "/v1/", OPENAI_API_KEY=KEY,
                       MINT_COMPAT_BASE_URL=base + "/v1", MINT_COMPAT_API_KEY="private-gateway-key",
                       ANTHROPIC_BASE_URL=base, ANTHROPIC_API_KEY="private-messages-key",
                       GEMINI_BASE_URL=base + "/v1beta/", GEMINI_API_KEY="private-gemini-key")

    def run(*replies, provider=None, fail=False, action="--list-models", **settings):
        server.calls, server.replies, other.calls = [], list(replies), []
        isolated = {k: v for k, v in {**env, **settings}.items() if v is not None}
        args = [mint, action]
        if provider:
            args.extend(["--provider", provider])
        result = subprocess.run(args, cwd=root, env=isolated, capture_output=True,
                                encoding="utf-8", input="", timeout=12)
        output = result.stdout + result.stderr
        assert (result.returncode != 0) == fail, output
        assert KEY not in output and "private-" not in output, output
        assert not other.calls and len(server.calls) == len(replies) and not server.replies, output
        profile = provider or isolated.get("MINT_PROVIDER", "openai")
        if server.calls:
            path = "/v1beta/models" if profile == "google" else "/v1/models"
            assert server.calls[0][1] == path, server.calls
        free = isolated.get("MINT_PRICE_PER_MTOK") == "0,0,0"
        for method, _, headers in server.calls:
            assert method == "GET" and headers.get("Content-Length", "0") == "0"
            assert "Proxy-Authorization" not in headers and "Transfer-Encoding" not in headers
            if profile == "google":
                assert not {"authorization", "x-api-key", "anthropic-version"} & {k.lower() for k in headers}
                assert headers.get("x-goog-api-key") == (None if free else env["GEMINI_API_KEY"])
            elif profile == "anthropic":
                assert headers.get("anthropic-version") == "2023-06-01"
                assert "Authorization" not in headers
                assert headers.get("x-api-key") == (None if free else env["ANTHROPIC_API_KEY"])
            else:
                key = env["MINT_COMPAT_API_KEY"] if profile == "openai-compatible" else KEY
                assert headers.get("Authorization") == (None if free else "Bearer " + key)
                assert "x-api-key" not in headers and "anthropic-version" not in headers
        return result.stdout

    # No configured model or price is needed to read a catalog. Keep invalid IDs out of the terminal.
    # 查询目录无需先配置模型或费率。无效标识不得出现在终端输出中。
    rates = "1,0.1,2"
    run(action="--models", OPENAI_MODEL="local-choice", MINT_PRICE_PER_MTOK=rates)
    model = "org/model-name:7b"
    invalid = ["", "private-space id", "private-tab\t", "private-line\n", "\x1bprivate-control",
               "private-\u202ereversed", "-private-flag", "private-" + "a" * 256, None, 42]
    data = [{"id": value} for value in [model, model, *invalid]] + [None, {}, "private-item"]
    output = run({"data": data})
    assert output.count(model) == 1 and "price unknown" in output.lower(), output
    assert "1 missing rate" in output and "0 incompatible" in output, output
    assert "0.000,0.000,0.000" not in output
    run({"data": []})

    # Sharing a URL must never allow a gateway to borrow the official provider's credentials.
    # 即便地址相同，网关也不能借用官方服务的凭据。
    catalog = {"data": [{"id": "gateway-model", "price": "0,0,0", "capabilities": {"tools": True}}]}
    output = run(catalog, provider="openai-compatible")
    assert "gateway-model" in output and "price unknown" in output.lower(), output
    assert "tools supported" in output, output
    output = run(catalog, MINT_PROVIDER="openai-compatible", MINT_PRICE_PER_MTOK=rates)
    assert "1.000,0.100,2.000" in output and "price unknown" not in output.lower(), output
    run(provider="openai-compatible", MINT_COMPAT_API_KEY=None, fail=True)
    run(OPENAI_API_KEY=None, fail=True)
    run(MINT_PRICE_PER_MTOK="invalid", fail=True)
    for profile in ("openai", "openai-compatible", "anthropic"):
        run(catalog, provider=profile, MINT_PRICE_PER_MTOK="0,0,0")
    run(catalog, provider="openai-compatible", MINT_COMPAT_API_KEY=None, MINT_PRICE_PER_MTOK="0,0,0")
    run(OPENAI_BASE_URL="https://catalog.invalid/v1", HTTPS_PROXY=base, MINT_PRICE_PER_MTOK="0,0,0", fail=True)

    # Follow only the encoded cursor on the original endpoint, never a server-provided URL.
    # 仅在原端点使用编码后的游标翻页，绝不访问服务端给出的跳转网址。
    cursor = "a/b+c%?d=e&f#g"
    first = {"data": [{"id": "alpha-model"}], "has_more": True, "last_id": cursor, "next": redirect}
    last = {"data": [{"id": "alpha-model"}, {"id": "beta-model", "max_tokens": 2000,
              "max_input_tokens": 32000}], "has_more": False}
    output = run(first, last, provider="anthropic")
    assert output.count("alpha-model") == output.count("beta-model") == 1, output
    assert "max input 32000" in output and "max output 2000" in output, output
    path = re.sub(r"%[0-9a-fA-F]{2}", lambda match: match.group().upper(), server.calls[1][1])
    assert path == "/v1/models?after_id=" + quote(cursor, safe=""), path
    assert "beta-model" in run(dict(last, has_more=None), provider="anthropic")
    assert len(server.calls) == 1
    run(dict(first, last_id=""), provider="anthropic", fail=True)
    run({"data": [], "has_more": True, "next": redirect}, provider="anthropic", fail=True)
    run(first, first, provider="anthropic", fail=True)
    run({"data": [{"id": "model-" + str(i)} for i in range(2049)]}, fail=True)
    run(*(dict(first, last_id=str(i)) for i in range(16)), provider="anthropic", fail=True)

    # Google's page tokens are opaque. Neither arbitrary resource paths nor embedding-only IDs are callable.
    # Google 的翻页令牌是不透明值。任意资源路径或仅支持嵌入的标识都不能作为生成模型。
    gemini = {"name": "models/gemini-test", "supportedGenerationMethods": ["countTokens", "generateContent"],
              "inputTokenLimit": 40960, "outputTokenLimit": 1024, "thinking": True}
    bad_names = ["private-path", "models/private-escape?x", "models/../private-model",
                 "models/private-id:generateContent", "models/private-gemini-key"]
    google_first = {"models": [gemini, *[dict(gemini, name=name) for name in bad_names],
                               dict(gemini, name="models/private-embed", supportedGenerationMethods=["embedContent"])],
                    "nextPageToken": cursor, "next": redirect}
    google_last = {"models": [gemini, dict(gemini, name="models/gemini-other")], "nextPageToken": ""}
    output = run(google_first, google_last, provider="google")
    assert output.count("gemini-test") == output.count("gemini-other") == 1 and "models/" not in output, output
    assert "max input 40960" in output and "max output 1024" in output and "reasoning" in output, output
    assert "price unknown" in output.lower() and "tools unknown" in output, output
    path = re.sub(r"%[0-9a-fA-F]{2}", lambda match: match.group().upper(), server.calls[1][1])
    assert path == "/v1beta/models?pageToken=" + quote(cursor, safe=""), path
    run(google_last, provider="google", MINT_PRICE_PER_MTOK="0,0,0", GEMINI_API_KEY=None)
    run(provider="google", GEMINI_API_KEY=None, fail=True)
    run(google_first, google_first, provider="google", fail=True)
    run(dict(google_first, nextPageToken=17), provider="google", fail=True)
    run({"data": []}, provider="google", fail=True)

    # Padding keeps the over-limit page valid JSON so a parse error cannot mask a missing size check.
    # 添加空格后页面仍是合法的 JSON，避免解析错误掩盖缺失的大小检查。
    for bad in ((307, catalog), (401, {"error": "private-auth"}), b'{"private-json":',
                {"data": "private-not-an-array"}, b'{"data":[]}'.ljust(PAGE_LIMIT + 1)):
        run(bad, fail=True)


if __name__ == "__main__":
    run_scripted(test_discovery, Catalog, Catalog)
