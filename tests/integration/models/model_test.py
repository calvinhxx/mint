"""Switch models in a pseudo-terminal and verify subsequent requests on loopback.
在伪终端中切换模型，通过本地回环服务核对后续请求。
"""

from contextlib import contextmanager
import json
import re
import signal
import sys
import threading

from support.cli import isolated_env
from support.gemini import reply as gemini_reply
from support.loopback import Endpoint, run_scripted
from support.responses import KEY, answer
from support.terminal import read_until, send_line, terminal, terminal_process


class Gateway(Endpoint):
    def do_GET(self):
        self.server.last_google_header = self.headers.get("x-goog-api-key")
        self.server.catalogs.append((self.path, self.headers.get("Authorization")))
        if self.server.stall:
            self.server.waiting.set()
            self.server.release.wait(8)
            return
        status, body = self.server.page
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_HEAD(self):
        self.server.probes.append((self.command, self.path, self.headers))
        self.send_response(401)
        self.end_headers()

    do_CONNECT = do_HEAD


def test_model(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    # Route unexpected external requests to the loopback proxy in this isolated environment.
    # 在隔离环境中将意外发出的外部请求转给本机回环代理。
    env = isolated_env(root, HTTPS_PROXY=base, ALL_PROXY=base)
    server.calls, server.probes, server.replies, server.catalogs = [], [], [], []
    server.waiting, server.release = threading.Event(), threading.Event()
    server.stall, server.page = False, (400, {})

    @contextmanager
    def chat(**settings):
        with terminal() as (master, slave):
            def send(line, reply=None, *, marker="mint> ", probe=False, page=None, interrupt=False):
                calls, probes, catalogs = len(server.calls), len(server.probes), len(server.catalogs)
                if reply is not None:
                    server.replies.append(answer(reply))
                server.page = page or (400, {})
                server.stall = interrupt
                send_line(master, line)
                try:
                    if interrupt:
                        assert server.waiting.wait(5), line
                        process.send_signal(signal.SIGINT)
                    output = read_until(master, marker)
                finally:
                    if interrupt:
                        server.release.set()
                assert len(server.calls) == calls + (reply is not None) and not server.replies, (line, output)
                assert len(server.probes) == probes + probe, (line, output)
                expected = [("/v1/models", "Bearer " + KEY)] if page or interrupt else []
                assert server.catalogs[catalogs:] == expected, (line, output)
                assert KEY not in output and "private-worker-key" not in output
                if reply is not None:
                    assert reply in output, output
                return output

            before = len(server.catalogs), len(server.probes), len(server.calls)
            with terminal_process([mint, "--delegate"], root, {**env, **settings}, slave) as process:
                read_until(master)
                assert before == (len(server.catalogs), len(server.probes), len(server.calls))
                yield send
                send_line(master, "/exit")
                assert process.wait(timeout=5) == 0

    def roles(output, main, child):
        assert re.search(r"Main\s+" + re.escape(main) + r"\s", output), output
        assert re.search(r"Subagent\s+" + re.escape(child) + r"\s", output), output

    with chat() as send:
        initial = send("/models")
        assert re.search(r"/model\b", initial), initial
        roles(initial, "gpt-5.4-mini", "gpt-5.4-mini")
        menu = send("/model", marker="Model> ")
        assert "OPENAI_API_KEY" in menu and "gpt-5.4-mini" in menu, menu
        assert "gpt-6-luna" not in menu and "gpt-6.2-sol" not in menu, menu
        levels = send("gpt-6-luna", marker="reasoning effort   gpt-6-luna> ")
        assert "xhigh" in levels and "max" in levels and "medium" in levels, levels
        roles(send("high"), "gpt-6-luna", "gpt-6-luna")
        assert "Reasoning effort: high." in send("/reasoning show")
        for cancel in ("0", ""):
            send("/model", marker="Model> ")
            send(cancel)
            roles(send("/models"), "gpt-6-luna", "gpt-6-luna")
        send("/model", marker="Model> ")
        assert "Invalid selection" in send("99999999999999999999999")
        assert "MINT_PRICE_PER_MTOK" in send("/model no-built-in-price")
        assert "Invalid model name" in send("/model two words")
        assert "Use /doctor" in send("/doctor networks")
        roles(send("/models"), "gpt-6-luna", "gpt-6-luna")

    with chat(MINT_PROVIDER="anthropic") as send:
        menu = send("/model", marker="Model> ")
        assert "ANTHROPIC_API_KEY" in menu and "claude-sonnet-5-5" in menu, menu
        assert "claude-haiku-5-5" not in menu and "gpt-" not in menu, menu
        levels = send("  claude-haiku-5-5 ", marker="reasoning effort   claude-haiku-5-5> ")
        assert "low" in levels and "high" in levels
        roles(send("default"), "claude-haiku-5-5", "claude-haiku-5-5")
        assert "long context above 100000" in send("/models")

    # The pinned child loses its inherited custom price if the parent changes.
    # 主模型变更时，固定的子模型可能无法再继承原先的自定义费率。
    with chat(OPENAI_BASE_URL=base, OPENAI_MODEL="custom", MINT_SUBAGENT_MODEL="custom",
              MINT_PRICE_PER_MTOK="1,0,2") as send:
        assert "MINT_SUBAGENT_PRICE_PER_MTOK" in send("/model replacement")
        roles(send("/models"), "custom", "custom")
    assert not server.calls and not server.probes and not server.catalogs

    with chat(OPENAI_MODEL="gateway-a", OPENAI_BASE_URL=base + "/v1", OPENAI_API_KEY=KEY,
              MINT_PRICE_PER_MTOK="0.75,0.075,4.50", MINT_SUBAGENT_MODEL="pinned",
              MINT_SUBAGENT_BASE_URL=base + "/worker", MINT_SUBAGENT_API_KEY="private-worker-key",
              MINT_SUBAGENT_PRICE_PER_MTOK="1,0.5,2") as send:
        send("first question", "first answer")
        # An unlisted current model and an incompatible entry must not shift the selection numbers.
        # 未列出的当前模型和不兼容条目都不应占用可选编号。
        entries = [{"id": "disabled", "capabilities": {"tools": False}},
                   {"id": "gateway-b"}, {"id": "gateway-c", "max_output_tokens": 150}]
        menu = send("/model", marker="Model> ", page=(200, {"data": entries}))
        assert "3 discovered" in menu and "2 selectable" in menu, menu
        assert menu.index("gateway-b") < menu.index("gateway-c") and "disabled" not in menu, menu
        roles(send("1"), "gateway-b", "pinned")
        listing = send("/models list")
        assert "disabled" in listing and "tools unsupported" in listing, listing
        assert "0 missing rates" in listing and "1 incompatible" in listing and "price unknown" not in listing
        assert "gateway-c" in send("/model", marker="Model> ")
        send("")
        assert "does not support agent tools" in send("/model disabled")
        roles(send("/models"), "gateway-b", "pinned")

        # Refresh the snapshot atomically. Both failure and cancellation must retain the last good one.
        # 原子刷新目录快照。请求失败或取消时，都要保留最近一次成功获取的目录。
        updated = entries + [{"id": "gateway-d"}]
        assert "gateway-d" in send("/models refresh", page=(200, {"data": updated}))
        assert "503" in send("/models refresh", page=(503, {}))
        assert "gateway-d" in send("/models list")
        send("/models refresh", interrupt=True)
        assert "gateway-d" in send("/models list")
        roles(send("/model gateway-c"), "gateway-c", "pinned")
        roles(send("/models"), "gateway-c", "pinned")

        # Probing after inference must not reuse its bearer token or change the previous usage.
        # 推理后的探测不得复用推理请求的密钥，也不得改变上一轮用量。
        assert "connect 15s, total 120s" in send("/doctor")
        assert "HEAD HTTP 401" in send("/doctor network", probe=True)
        assert "HEAD=reached" in send("/providers")
        method, path, headers = server.probes[0]
        assert (method, path) == ("HEAD", "/v1/") and "Authorization" not in headers
        usage = send("/usage")
        assert "gateway-a" in usage and "gateway-c" not in usage and "$0.000930" in usage, usage
        assert "first answer" in send("/history")
        assert "Trace #1" in send("/trace")
        send("second question", "second answer")
        assert "gateway-c" in send("/usage")
        assert [(path, auth, body["model"]) for path, auth, body in server.calls] == [
            ("/v1/responses", "Bearer " + KEY, name) for name in ("gateway-a", "gateway-c")]
        assert server.calls[-1][2]["max_output_tokens"] == 150
        assert server.calls[-1][2]["input"] == [
            {"role": "user", "content": "first question"},
            {"role": "assistant", "content": "first answer"},
            {"role": "user", "content": "second question"}]

    # Discovery and switching must use the same defaults as the active conversation.
    # 模型发现和切换必须沿用当前会话启动时的默认配置。
    home = root / "settings"
    home.mkdir()
    config = home / "config.json"
    route = {"model": "local-a", "base_url": base + "/v1", "price_per_mtok": "1,0.1,2",
             "max_output_tokens": 240}
    config.write_text(json.dumps(route), encoding="utf-8")
    with chat(MINT_HOME=str(home), OPENAI_API_KEY=KEY) as send:
        roles(send("/models"), "local-a", "local-a")
        config.write_text(json.dumps(dict(route, model="next", price_per_mtok="4,0.2,6",
                                          base_url=base + "/different", max_output_tokens=160)), encoding="utf-8")
        catalog = send("/models refresh", page=(200, {"data": [{"id": "local-b"}]}))
        assert "1.000,0.100,2.000" in catalog and "price_per_mtok in config.json" in catalog, catalog
        switched = send("/model local-b")
        roles(switched, "local-b", "local-b")
        assert "Fixed rates apply" in switched, switched
        send("after switch", "same settings")
        assert server.calls[-1][0] == "/v1/responses"
        assert server.calls[-1][2]["max_output_tokens"] == 240
    with chat(MINT_HOME=str(home), OPENAI_API_KEY=KEY) as send:
        roles(send("/models"), "next", "next")
        send("new process", "new settings")
        assert server.calls[-1][0] == "/different/responses"
        assert server.calls[-1][2]["max_output_tokens"] == 160

    multiple_providers(mint, root, server, base)
    model_preferences(mint, root)


def multiple_providers(mint, root, server, base):
    google_key = "private-google-key"
    config = root / "multi" / "config.json"
    config.parent.mkdir()
    config.write_text(json.dumps({"favorite_models": ["google:shared", "openai:shared", "google:shared"]}),
                      encoding="utf-8")
    env = isolated_env(root, MINT_HOME=str(root / "multi"), TERM="dumb", HTTPS_PROXY=base, ALL_PROXY=base,
                       OPENAI_MODEL="shared", OPENAI_API_KEY=KEY, OPENAI_BASE_URL=base + "/v1",
                       GEMINI_API_KEY=google_key, GEMINI_BASE_URL=base + "/v1beta",
                       MINT_PRICE_PER_MTOK="1,0.1,2", MINT_MODELS_DEV="off")
    server.calls, server.probes, server.replies, server.catalogs = [], [], [], []
    with terminal() as (master, slave), terminal_process([mint], root, env, slave) as process:
        read_until(master)

        def send(line, marker="mint> "):
            send_line(master, line)
            out = read_until(master, marker)
            assert KEY not in out and google_key not in out, out
            return out

        # Local checks and opening a provider menu do not authenticate to any vendor.
        # 本地检查和打开服务商菜单都不会向任何服务商发起认证请求。
        providers = send("/providers")
        assert "openai" in providers and "google" in providers and "Gemini" in providers
        assert "catalog=unchecked" in providers and "HEAD=unchecked" in providers
        assert "System credential store requires an official" in send("/connect google keychain")
        assert "ANTHROPIC_API_KEY" in providers and "127.0.0.1" not in providers
        assert "GEMINI_API_KEY" in send("/connect google")
        assert "Never paste keys" in send("/connect google input")
        assert "No recent" in send("/models recent")
        first = send("/model", "Provider> ")
        assert "openai" in first and "google" in first and "anthropic" not in first
        assert first.count("google:shared") == 1 and "favorite" in first
        assert "unchanged" in send("")
        assert "Unknown provider" in send("/models list missing")
        assert not server.calls and not server.catalogs and not server.probes

        # IDs can be identical across services. Keep account metadata and snapshots separate.
        # 不同服务可返回同名模型，账户元数据和快照必须隔离。
        server.page = (200, {"data": [{"id": "shared", "capabilities": {"tools": False}},
                                      {"id": "google:opaque"}, {"id": "openai-only"}]})
        assert "openai-only" in send("/models list")
        assert "catalog=3 (cached)" in send("/providers")
        assert server.catalogs == [("/v1/models", "Bearer " + KEY)] and server.last_google_header is None
        send("/model", "Provider> ")
        menu = send("openai", "Model> ")
        assert "google:opaque" in menu and "openai-only" in menu
        assert "Chat kept" in send("1")
        assert "google:opaque (Responses)" in send("/models")
        server.page = (200, {"models": [
            {"name": "models/shared", "supportedGenerationMethods": ["generateContent"]},
            {"name": "models/gemini-only", "supportedGenerationMethods": ["generateContent"]}]})
        send("/model", "Provider> ")
        menu = send("google", "Model> ")
        assert "gemini-only" in menu and "openai-only" not in menu and "fresh chat" in menu, menu
        assert server.catalogs[-1] == ("/v1beta/models", None) and server.last_google_header == google_key
        assert "Provider switched to google" in send("1")
        assert "shared (Gemini)" in send("/models")
        recent = send("/models recent", "Recent> ")
        assert recent.index("google:shared") < recent.index("openai:google:opaque")
        send("")
        assert "google:shared" in send("/models favorites", "Favorite> ")
        assert "refreshed" in send("google:shared")
        assert "gemini-only" in send("/models list")
        assert "openai-only" in send("/models list openai")
        assert len(server.catalogs) == 2 and not server.calls
        server.page = (503, {})
        fallback = send("/models refresh openai")
        assert "503" in fallback and "openai-only" in fallback and "gemini-only" not in fallback
        assert "catalog=3 (stale)" in send("/providers")
        assert "gemini-only" in send("/models list")
        assert "does not support agent tools" in send("/model openai:shared")
        assert "shared (Gemini)" in send("/models")

        # Require an explicit save or clear for unsaved chats. Never replay another provider's history.
        # 未保存的会话必须明确保存或清空。绝不向其他服务商重放历史记录。
        send("/stream off")
        server.replies.append(gemini_reply({"text": "Google message"}))
        assert "Google message" in send("Google prompt")
        assert server.calls[-1][0] == "/v1beta/models/shared:generateContent"
        assert "save" in send("/model openai:openai-only")
        assert "Google message" in send("/history")
        send("/save googlechat")
        assert "Provider switched to openai" in send("/model openai:openai-only")
        assert "No completed" in send("/history")
        assert "different API endpoint" in send("/resume googlechat")
        server.replies.append(answer("OpenAI message"))
        assert "OpenAI message" in send("OpenAI prompt")
        assert server.calls[-1][2]["input"] == [{"role": "user", "content": "OpenAI prompt"}]
        send("/save openaichat")
        before = next(line for line in send("/budget").splitlines() if line.startswith("Run  "))
        assert "Provider switched to google" in send("/model google:shared")
        assert "2 requests" in before and before in send("/budget")
        assert "No traces." in send("/trace")
        assert "Resumed googlechat" in send("/resume googlechat")
        assert "Google message" in send("/history")
        assert len(server.catalogs) == 3 and not server.probes and len(server.calls) == 2
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0

    # A carried durable conversation needs a new endpoint-scoped session before the next question.
    # 跨服务商保留的持久对话必须在下次提问前获得新端点的独立会话。
    with terminal() as (master, slave), terminal_process(
            [mint, "--durable", "--session", "carry"], root, env, slave) as process:
        read_until(master)
        send("/stream off")
        server.replies.append(answer("first response"))
        assert "first response" in send("first question")
        switched = send("/model --keep-chat google:shared")
        assert "Chat history kept" in switched and "Durable session  auto-" in switched, switched
        assert "first response" in send("/history")
        server.replies.append(gemini_reply({"text": "second response"}))
        assert "second response" in send("second question")
        assert "first question" in json.dumps(server.calls[-1][2]["contents"])
        assert "different API endpoint" in send("/resume carry")
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0


def model_preferences(mint, root):
    home = root / "preferences"
    home.mkdir()
    google = isolated_env(root, MINT_HOME=str(home), TERM="dumb", MINT_MODELS_DEV="off",
                          GEMINI_API_KEY="fake-google-test-value")
    with terminal() as (master, slave), terminal_process([mint, "--no-history"], root, google, slave) as process:
        welcome = read_until(master)
        assert "Configured alternatives  /model google:" in welcome, welcome
        assert "fake-google-test-value" not in welcome
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    config = home / "config.json"
    config.write_text('{"max_steps":7,"web":{"mode":"off"}}', encoding="utf-8")
    recent = home / "recent-models.json"
    env = isolated_env(root, MINT_HOME=str(home), TERM="dumb", MINT_MODELS_DEV="off",
                       OPENAI_API_KEY=KEY, GEMINI_API_KEY="fake-google-test-value")
    with terminal() as (master, slave), terminal_process([mint], root, env, slave) as process:
        read_until(master)

        def local(line, marker="mint> "):
            send_line(master, line)
            return read_until(master, marker)

        if sys.platform == "darwin":
            # Empty input cancels before any operating system credential access.
            # 空输入在访问系统凭据之前取消操作。
            local("/connect google keychain", "Enter cancels)> ")
            assert "cancelled" in local("")
            # Reject an invalid value before invoking the Keychain backend and verify echo is disabled.
            # 在进入钥匙串后端前拒绝无效输入，同时验证终端回显已关闭。
            local("/connect google keychain", "Enter cancels)> ")
            invalid = local("invalid value with spaces")
            assert "Expected a nonempty API key" in invalid and "invalid value with spaces" not in invalid
            assert "invalid value with spaces" not in local("/recall invalid")
            assert "keychain_providers" not in config.read_text(encoding="utf-8")
        assert "Provider switched to google" in local("/model google:gemini-3.1-flash-lite")
        out = local("/models favorite")
        assert "Favorited google:" in out, out
        out = local("/models default")
        assert "Saved default google:" in out, out
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    prefs = json.loads(config.read_text(encoding="utf-8"))
    assert prefs == {"max_steps": 7, "web": {"mode": "off"}, "provider": "google",
                     "model": "gemini-3.1-flash-lite", "favorite_models": ["google:gemini-3.1-flash-lite"]}, prefs
    saved = recent.read_bytes()
    assert json.loads(saved) == ["google:gemini-3.1-flash-lite", "openai:gpt-5.4-mini"]
    with terminal() as (master, slave), terminal_process([mint], root, env, slave) as process:
        assert "gemini-3.1-flash-lite" in read_until(master)
        assert "openai:gpt-5.4-mini" in local("/models recent", "Recent> ")
        local("")
        out = local("/models unfavorite")
        assert "Unfavorited google:" in out, out
        assert "Use /models favorite" in local("/models favorites")
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    assert json.loads(config.read_text(encoding="utf-8"))["favorite_models"] == []
    with terminal() as (master, slave), terminal_process([mint, "--no-history"], root, env, slave) as process:
        read_until(master)
        assert "No recent" in local("/models recent")
        assert "Provider switched to openai" in local("/model openai:gpt-5.4-mini")
        send_line(master, "/exit")
        assert process.wait(timeout=5) == 0
    assert recent.read_bytes() == saved


if __name__ == "__main__":
    run_scripted(test_model, Gateway)
