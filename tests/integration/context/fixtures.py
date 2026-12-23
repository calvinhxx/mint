"""Local provider fixtures for context and summary tests.
上下文与摘要测试共用的本地服务商配置和响应。
"""

import json

from support.cli import responses_env
from support.messages import reply
from support.responses import KEY, answer


def context_env(root, server, **overrides):
    base = f"http://127.0.0.1:{server.server_port}"
    settings = {
        "MINT_MODELS_DEV": "off",
        "MINT_PRICE_PER_MTOK": "1,0.1,2",
        "MINT_COMPAT_BASE_URL": base + "/v1",
        "MINT_COMPAT_MODEL": "local",
        "ANTHROPIC_BASE_URL": base,
        "ANTHROPIC_API_KEY": KEY,
        "ANTHROPIC_MODEL": "claude-test",
    }
    settings.update(overrides)
    return responses_env(root, server, **settings)


def scripted_replies(items, messages):
    for item in items:
        if isinstance(item, str):
            item = reply({"type": "text", "text": item}) if messages else answer(item)
        yield item


def encoded(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))
