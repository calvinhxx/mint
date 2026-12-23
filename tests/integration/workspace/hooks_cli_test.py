"""Verify opt-in lifecycle hooks: pre_turn block/allow, pre_tool filter, post_turn, and clean env.
验证可选生命周期钩子：pre_turn 拦截/放行、pre_tool 过滤、post_turn 回调及环境变量隔离。
"""

from functools import partial
import json
import os
import sys

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import CALL, MESSAGE, call, check_replay, completed


HOOK_SCRIPT = r"""
import json
import os
import sys

mode = sys.argv[1]
payload = json.load(sys.stdin)
assert "OPENAI_API_KEY" not in os.environ, "API key leaked into hook"
assert "event" in payload and "model" in payload

if mode == "block_turn":
    sys.stdout.write("policy denied")
    sys.exit(2)
elif mode == "allow_turn":
    sys.exit(0)
elif mode == "filter_tool":
    if payload["detail"] == "read_file":
        sys.stdout.write("read_file disabled")
        sys.exit(3)
    sys.exit(0)
elif mode == "post_record":
    with open("post_hook.json", "w", encoding="utf-8") as fh:
        json.dump(payload, fh)
    sys.exit(0)
elif mode == "post_tool_record":
    with open("post_tool_hook.json", "w", encoding="utf-8") as fh:
        json.dump(payload, fh)
    sys.exit(0)
elif mode == "inspect_args":
    if payload["detail"] == "web_fetch":
        assert payload["arguments"]["url"].endswith("/input"), payload
        sys.stdout.write("web input disabled")
        sys.exit(3)
    if payload["detail"] == "read_file":
        assert isinstance(payload.get("arguments"), dict) and payload["arguments"].get("path") == "note.txt", payload
        sys.stdout.write("read_file disabled")
        sys.exit(3)
    sys.exit(0)
"""


def test_hooks_cli(mint, root, server):
    script = root / "hook.py"
    script.write_text(HOOK_SCRIPT, encoding="utf-8")
    hook = lambda mode: f"'{sys.executable}' '{script}' {mode}"

    env = responses_env(root, server, PATH=os.environ.get("PATH", os.defpath))
    run = partial(run_cli, mint, root, server, env=env, timeout=15)

    # Input reads must honor tool policy even before the first inference.
    # 模型首次推理之前的输入读取也必须遵守工具策略。
    rejected = run("--hook", f"pre_tool={hook('inspect_args')}",
                   f"http://127.0.0.1:{server.server_port}/input", extra_env={"MINT_WEB_ALLOW_LOOPBACK": "1"})
    assert rejected.returncode != 0 and "web input disabled" in rejected.stderr, rejected

    # pre_turn blocking stops before any model request (plain and --json).
    # pre_turn 拦截会在发送任何模型请求前中止执行。
    blocked = run("--hook", f"pre_turn={hook('block_turn')}", "hi")
    assert blocked.returncode == 1 and not server.calls and "policy denied" in blocked.stderr, blocked

    blocked_json = run("--json", "--hook", f"pre_turn={hook('block_turn')}", "hi")
    assert blocked_json.returncode == 1 and not server.calls
    assert json.loads(blocked_json.stdout.strip())["type"] == "error"

    # pre_tool blocks read_file while allowing list_files; post_turn records completion.
    # pre_tool 拦截 read_file 同时放行 list_files；post_turn 记录完成状态。
    (root / "note.txt").write_text("secret", encoding="utf-8")
    ls_call = call("ls1", "list_files", path=".")
    ok = run("--hook", f"pre_turn={hook('allow_turn')}",
             "--hook", f"pre_tool={hook('inspect_args')}",
             "--hook", f"post_tool={hook('post_tool_record')}",
             "--hook", f"post_turn={hook('post_record')}",
             "inspect",
             replies=[completed(CALL, ls_call), completed(MESSAGE)])
    assert ok.returncode == 0 and ok.stdout == "found it\n", ok
    outputs = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [CALL, ls_call])
    assert "Blocked by pre_tool hook: read_file disabled" in outputs["call_1"], outputs
    assert "note.txt" in outputs["ls1"], outputs
    post = json.loads((root / "post_hook.json").read_text(encoding="utf-8"))
    assert post["event"] == "post_turn" and post["detail"] == "completed", post
    post_tool = json.loads((root / "post_tool_hook.json").read_text(encoding="utf-8"))
    assert post_tool["event"] == "post_tool" and post_tool["detail"] == "list_files", post_tool
    assert post_tool["arguments"]["path"] == ".", post_tool


if __name__ == "__main__":
    run_scripted(test_hooks_cli)
