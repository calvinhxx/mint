"""Check registry pricing and account visibility with local metadata and a loopback gateway.
使用本地元数据与回环网关验证模型注册表的定价和账号可见范围。
"""

from http.server import BaseHTTPRequestHandler
import json
import os
import subprocess

from support.cli import isolated_env
from support.loopback import run_scripted
from support.responses import KEY


class Gateway(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        self.server.calls.append((self.command, self.path, self.headers.get("Authorization")))
        data = json.dumps({"data": [{"id": "mint-future", "cost": {"input": 0, "output": 0}}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    do_POST = do_HEAD = do_CONNECT = do_GET


def test_registry(mint, root, server):
    base = f"http://127.0.0.1:{server.server_port}"
    env = isolated_env(root, HTTPS_PROXY=base, ALL_PROXY=base)

    def run(*args, fail=False, listing=False, **settings):
        server.calls = []
        action = "--list-models" if listing else "--models"
        result = subprocess.run([mint, action, *args], cwd=root, env={**env, **settings},
                                encoding="utf-8", input="", capture_output=True, timeout=10)
        output = result.stdout + result.stderr
        assert (result.returncode != 0) == fail, (args, output)
        assert KEY not in output and "private-" not in output, output
        expected = [("GET", "/v1/models", "Bearer " + KEY)] if listing else []
        assert server.calls == expected, (server.calls, output)
        return output

    def write(path, **providers):
        snapshot = {name: {"id": name, "models": {model["id"]: model for model in models}}
                    for name, models in providers.items()}
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(snapshot), encoding="utf-8")

    default = root / ".mint" / "cache" / "models.dev.json"
    custom = root / "state" / "cache" / "models.dev.json"
    local = root / "custom.json"
    price = {"input": 1.25, "cache_read": 0.125, "output": 5, "cache_write": 1.5}
    model = {"id": "mint-future", "cost": price, "tool_call": True, "limit": {"context": 32000, "output": 1024}}
    other = dict(model, cost={"input": 3, "cache_read": 0.3, "output": 12, "cache_write": 3.75})
    rates = "1.250,0.125,5.000,1.500"
    other_rates = "3.000,0.300,12.000,3.750"
    main = ("--model", model["id"])
    write(default, openai=[model, dict(model, id="unlisted"), dict(model, id="gpt-5.4-mini"),
                           dict(model, id="no-tools", tool_call=False), dict(model, id="unknown-tools", tool_call=None)],
          anthropic=[other])

    # The offline command never needs credentials or a network refresh.
    # 离线检查无需密钥，也不触发网络刷新。
    output = run(*main)
    assert rates in output and "Models.dev" in output and other_rates not in output, output
    # Verify native defaults and an explicitly priced proxy without sending a model request.
    # 验证原生默认费率及显式定价代理，全程不发送模型请求。
    google = ("--provider", "google")
    output = run(*google, MINT_MODELS_DEV="off")
    assert "gemini-3.1-flash-lite" in output and "0.250,0.025,1.500,0.250" in output, output
    run(*google, GEMINI_BASE_URL=base, fail=True)
    assert rates in run(*google, GEMINI_BASE_URL=base, MINT_PRICE_PER_MTOK="1.25,0.125,5,1.5")
    for name in ("gemini-3-pro-image", "gemini-3.1-flash-tts-preview", "gemini-embedding-001"):
        run(*google, "--model", name, MINT_PRICE_PER_MTOK="1,0,2", fail=True)
    write(local, google=[model, dict(model, id="media", modalities={"output": ["audio"]})])
    assert rates in run(*google, *main, MINT_MODELS_DEV=str(local))
    run(*google, *main, MINT_MODELS_DEV=str(local), GEMINI_BASE_URL=base, fail=True)
    run(*google, "--model", "media", MINT_MODELS_DEV=str(local), fail=True)
    output = run("--delegate", "--parallel-subagents", "--subagent-provider", "anthropic",
                 "--subagent2-provider", "google", MINT_MODELS_DEV="off")
    for name in ("gpt-5.4-mini", "claude-sonnet-5-5", "gemini-3.1-flash-lite"):
        assert name in output, output
    for invalid in ("", "0", "1023", "1000000001", "1.5", "-1024", "unlimited"):
        assert "MINT_CONTEXT_TOKENS" in run(*main, MINT_CONTEXT_TOKENS=invalid, fail=True)
    for boundary in ("1024", "1000000000"):
        assert rates in run(*main, MINT_CONTEXT_TOKENS=boundary)
    assert rates in run("--model", "unknown-tools")
    run("--model", "no-tools", fail=True)
    run("--model", "mint-future-snapshot", fail=True)
    assert "--sync-models" not in run(*main, fail=True, MINT_MODELS_DEV="off")
    os.utime(default, (1, 1))
    assert "stale cache" in run(*main)
    os.utime(default)
    write(custom, openai=[other])
    assert other_rates in run(*main, MINT_HOME=str(custom.parent.parent))
    write(local, openai=[model])
    assert rates in run(*main, MINT_HOME=str(custom.parent.parent), MINT_MODELS_DEV=str(local))

    # Resolve prices per role. Built-in rates outrank metadata, and explicit prices outrank both.
    # 各角色独立确定费率。内置价格优先于元数据，显式价格优先于两者。
    output = run(*main, "--delegate", "--parallel-subagents",
                 MINT_SUBAGENT_PROVIDER="anthropic", MINT_SUBAGENT_MODEL=model["id"],
                 MINT_SUBAGENT2_PRICE_PER_MTOK="7,0.7,14,8")
    for role, expected in (("Main", rates), ("Subagent 1", other_rates), ("Subagent 2", "7.000,0.700,14.000,8.000")):
        assert any(line.startswith(role) and expected in line for line in output.splitlines()), output
    assert run(*main, "--delegate").count(rates) == 2
    assert "0.750,0.075,4.500,0.750" in run("--model", "gpt-5.4-mini")
    for name in ("gpt-5.4-mini", model["id"]):
        assert "2.000,0.200,8.000,2.500" in run("--model", name, MINT_PRICE_PER_MTOK="2,0.2,8,2.5")

    # Distinct synthetic rates catch a snapshot accidentally inheriting a sibling variant's price.
    # 为各基础模型设置不同的模拟费率，防止快照误用相近变体的价格。
    snapshots = {
        "gpt-4.1": "2025-04-14", "gpt-4.1-mini": "2025-04-14", "gpt-4o-mini": "2024-07-18",
        "gpt-5.1": "2025-11-13", "gpt-5.2": "2025-12-11", "gpt-5.2-pro": "2025-12-11",
        "gpt-5.4": "2026-03-05", "gpt-5.4-nano": "2026-03-17", "gpt-5.4-pro": "2026-03-05",
        "gpt-5.5": "2026-04-23", "gpt-5.5-pro": "2026-04-23",
    }
    fixtures = [dict(model, id=name, cost=dict(price, output=100 + i)) for i, name in enumerate(snapshots)]
    write(local, openai=fixtures)
    for i, (name, date) in enumerate(snapshots.items()):
        snapshot = f"{name}-{date}"
        output = run("--model", snapshot, MINT_MODELS_DEV=str(local))
        assert snapshot in output and f"Models.dev via {name}" in output, output
        assert f"1.250,0.125,{100 + i}.000,1.500" in output, output

    # Only verified IDs on the official OpenAI route can fall back to a base record.
    # 只有官方 OpenAI 路由上已核实的快照 ID 才能回退到基础模型记录。
    dated = ("--model", "gpt-5.4-2026-03-05")
    assert run(*dated, "--delegate", MINT_MODELS_DEV=str(local)).count("Models.dev via gpt-5.4") == 2
    run("--model", "gpt-5.4-2026-03-06", fail=True, MINT_MODELS_DEV=str(local))
    run(*dated, fail=True, MINT_MODELS_DEV=str(local), OPENAI_BASE_URL=base + "/v1")
    run(*dated, fail=True, MINT_MODELS_DEV="off")
    write(local, openai=[model])
    run(*dated, fail=True, MINT_MODELS_DEV=str(local))
    write(local, openai=[dict(model, id="gpt-5.4"), dict(other, id=dated[1])])
    output = run(*dated, MINT_MODELS_DEV=str(local))
    assert other_rates in output and "Models.dev via" not in output, output
    output = run(*dated, MINT_MODELS_DEV=str(local), MINT_PRICE_PER_MTOK="2,0.2,8,2.5")
    assert "2.000,0.200,8.000,2.500" in output and "Models.dev via" not in output, output

    # Pricing cannot make a specialized audio endpoint accept a Responses request.
    # 配置费率无法让专用音频端点接受 Responses 请求。
    assert "5.000,0.500,30.000,5.000" in run("--model", "chat-latest", MINT_MODELS_DEV="off")
    run("--model", "chat-latest", fail=True, OPENAI_BASE_URL=base + "/v1")
    run("--provider", "openai-compatible", "--model", "chat-latest", fail=True,
        MINT_COMPAT_BASE_URL="https://api.openai.com/v1")
    for name in ("gpt-live-1", "gpt-audio", "gpt-realtime", "gpt-4o-mini-transcribe", "gpt-4o-mini-tts"):
        run("--model", name, fail=True, MINT_PRICE_PER_MTOK="1,0,2")
        output = run("--model", name, OPENAI_BASE_URL=base + "/v1", MINT_PRICE_PER_MTOK="1,0,2")
        assert name in output and "1.000,0.000,2.000,1.000" in output, output

    # Invalid or zero metadata must never grant a free route or silently fall back to another price.
    # 元数据中的非法或零费率不得开启免费路由，也不得静默沿用其他价格。
    for cost in ({"input": 0, "output": 0}, {"input": -1, "output": 1}, {"input": 1},
                 {"input": "private-cost", "output": 1}):
        write(local, openai=[dict(model, cost=cost)])
        run(*main, fail=True, MINT_MODELS_DEV=str(local))

    # Provider, endpoint and model must all match. Metadata cannot expand the account's catalog.
    # 服务商、端点与模型标识必须全部匹配，元数据不能扩大账号可见的目录。
    run(*main, fail=True, OPENAI_BASE_URL=base + "/v1")
    run(*main, fail=True, OPENAI_BASE_URL="https://api.openai.com/v1/private-other")
    run(*main, "--provider", "openai-compatible", fail=True, MINT_COMPAT_BASE_URL="https://api.openai.com/v1")
    output = run("--provider", "openai-compatible", listing=True,
                 MINT_COMPAT_BASE_URL=base + "/v1", MINT_COMPAT_API_KEY=KEY)
    assert model["id"] in output and "unlisted" not in output and "price unknown" in output.lower(), output
    assert rates not in output and other_rates not in output, output


if __name__ == "__main__":
    run_scripted(test_registry, Gateway)
