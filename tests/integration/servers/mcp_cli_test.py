"""Verify read-only stdio MCP client allowlisting, env isolation, truncation, timeout, and delegation.
验证只读标准输入输出 MCP 客户端的白名单过滤、环境隔离、输出截断、超时以及委派隔离。
"""

from functools import partial
import json
import os
import shlex
import sys

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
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
            # A heartbeat must not reset the one-second timeout for the original request.
            # 心跳消息不能重置原请求的一秒超时。
            for _ in range(5):
                time.sleep(0.25)
                send({"jsonrpc": "2.0", "method": "notifications/message", "params": {"data": "working"}})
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
    script = root / "中文 MCP server.py"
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


if __name__ == "__main__":
    run_scripted(test_mcp_cli)
