"""Verify ~/.mint/config.json defaults, precedence, cross-provider isolation and safety.
验证 ~/.mint/config.json 默认配置、优先级、跨服务隔离及安全限制。
"""

from functools import partial
import json

from support.cli import isolated_env, run_cli
from support.loopback import run_scripted
from support.responses import KEY, answer


def chat_answer(text):
    return 200, {
        "choices": [{"index": 0, "message": {"role": "assistant", "content": text}, "finish_reason": "stop"}],
        "usage": {"prompt_tokens": 100, "completion_tokens": 10, "total_tokens": 110},
    }


def test_user_config_cli(mint, root, server):
    mint_home = root / "state"
    mint_home.mkdir()
    base = f"http://127.0.0.1:{server.server_port}/v1"
    config_file = mint_home / "config.json"
    config_file.write_text(json.dumps({
        "provider": "openai-chat",
        "model": "cfg-chat",
        "base_url": base,
        "price_per_mtok": "0,0,0",
        "max_steps": 5,
        "run_usd": "1.25",
        "sandbox": "read-only",
    }), encoding="utf-8")

    env = isolated_env(root, MINT_HOME=str(mint_home), MINT_MODELS_DEV="off")
    run = partial(run_cli, mint, root, server, env=env)

    # Config defaults select openai-chat without any env vars.
    # 未设置环境变量时，默认从 config.json 加载 openai-chat 配置。
    res = run("hello", replies=[chat_answer("ok")])
    assert res.returncode == 0 and res.stdout == "ok\n", res.stderr
    assert "Requests 1/5" in res.stderr, res.stderr
    assert server.calls[0][0] == "/v1/chat/completions"
    assert server.calls[0][1] is None and server.calls[0][2]["model"] == "cfg-chat"

    # Environment variable overrides config.json model.
    # 环境变量优先级高于 config.json。
    env_res = run("hello", replies=[chat_answer("env-ok")], extra_env={"MINT_CHAT_MODEL": "env-chat"})
    assert env_res.returncode == 0 and server.calls[0][2]["model"] == "env-chat"

    # CLI flag overrides env and config.json.
    # 命令行参数优先级高于环境变量与 config.json。
    cli_res = run("--model", "flag-chat", "hello", replies=[chat_answer("flag-ok")],
                  extra_env={"MINT_CHAT_MODEL": "env-chat"})
    assert cli_res.returncode == 0 and server.calls[0][2]["model"] == "flag-chat"

    # Switching --provider must not inherit another provider's model/base_url/price.
    # 临时切换 --provider 时，不得继承其他服务商的 model、base_url 或 price。
    iso = run("--provider", "openai", "hello", replies=[answer("iso-ok")],
              extra_env={"OPENAI_API_KEY": KEY, "OPENAI_BASE_URL": base, "MINT_PRICE_PER_MTOK": "0,0,0"})
    assert iso.returncode == 0 and server.calls[0][0] == "/v1/responses"
    assert server.calls[0][2]["model"] == "gpt-5.4-mini"

    # --doctor reports loaded config and sandbox availability without leaking URLs or keys.
    # --doctor 显示已加载配置文件和沙箱状态，且不泄露地址或密钥。
    doc = run("--doctor")
    assert doc.returncode == 0 and "Config  loaded (~/.mint/config.json)" in doc.stdout, doc.stdout
    assert ("Shell sandbox  " in doc.stdout) == ("shell=yes" in doc.stdout), doc.stdout
    assert "Remaining $1.250000" in doc.stdout, doc.stdout
    assert base not in doc.stdout

    # The file and the environment must enforce the same tool-call ceiling.
    # 配置文件和环境变量必须执行相同的工具次数上限。
    for count in (0, 256, 257):
        config_file.write_text(json.dumps({"max_calls": count}), encoding="utf-8")
        result = run("--models")
        assert (result.returncode == 0) == (count <= 256), result
        if count > 256:
            assert "max_calls" in result.stderr, result
            sync = run("--sync-models")
            assert sync.returncode != 0 and "Models.dev disabled" in sync.stderr, sync

    # A dedicated child gateway can be configured without a global gateway address or model.
    # 子代理可单独配置网关，无需额外设置全局网关地址或模型。
    config_file.write_text(json.dumps({
        "provider": "openai",
        "subagent_provider": "openai-compatible",
        "subagent_model": "local-worker",
        "subagent_base_url": base + "/",
        "subagent_price_per_mtok": "0,0,0",
    }), encoding="utf-8")
    routes = run("--models", "--delegate", "--parallel-subagents")
    assert routes.returncode == 0 and routes.stdout.count("local-worker") == 2, routes
    assert "0.000,0.000,0.000,0.000" in routes.stdout and not server.calls
    # A changed route must supply its own price instead of reusing the first child's rate.
    # 修改后的路由必须提供自己的费率，不能复用第一个子代理的费率。
    missing = run("--models", "--delegate", "--parallel-subagents",
                  extra_env={"MINT_SUBAGENT2_BASE_URL": base + "/different"})
    assert missing.returncode != 0 and "MINT_SUBAGENT2_PRICE_PER_MTOK" in missing.stderr
    assert not server.calls

    # Forbidden permission/credential keys are rejected before any request.
    # 拒绝包含权限或凭据键的 config.json，且不发送任何请求。
    config_file.write_text(json.dumps({"shell": True}), encoding="utf-8")
    bad = run("hello")
    assert bad.returncode != 0 and "config.json" in bad.stderr and not server.calls


if __name__ == "__main__":
    run_scripted(test_user_config_cli)
