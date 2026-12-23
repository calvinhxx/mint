"""Launch Mint against an isolated home and a scripted loopback endpoint.
使用隔离的用户目录和按预设脚本响应的回环服务启动 Mint。
"""

import os
import subprocess

from support.responses import KEY


def isolated_env(home, **settings):
    # Never inherit model credentials, proxy settings or user configuration from the test runner.
    # 不从测试进程继承模型凭据、代理设置或用户配置。
    env = {"HOME": str(home), "MINT_MAX_RETRIES": "0"}
    if os.name == "nt":
        env.update(SystemRoot=os.environ["SystemRoot"], USERPROFILE=str(home))
    env.update(settings)
    return {key: value for key, value in env.items() if value is not None}


def responses_env(home, server, **overrides):
    settings = {
        "OPENAI_BASE_URL": f"http://127.0.0.1:{server.server_port}/v1",
        "OPENAI_API_KEY": KEY,
        "OPENAI_MODEL": "mint-test",
        "MINT_PRICE_PER_MTOK": "0.75,0.075,4.50",
    }
    settings.update(overrides)
    return isolated_env(home, **settings)


def run_cli(mint, cwd, server, *args, env, replies=(), stdin="", timeout=10, extra_env=None):
    """Run one command and verify that every scripted response was used exactly once.
    执行一次命令，核对每条预设响应都恰好使用一次。
    """
    server.calls, server.replies = [], list(replies)
    expected = len(server.replies)
    if extra_env:
        env = {k: v for k, v in {**env, **extra_env}.items() if v is not None}
    result = subprocess.run([mint, *args], cwd=cwd, env=env, input=stdin, encoding="utf-8",
                            capture_output=True, timeout=timeout)
    assert len(server.calls) == expected and not server.replies, (
        f"Expected {expected} requests, saw {len(server.calls)}, {len(server.replies)} replies left",
        result.stderr,
    )
    return result
