"""Check directory-specific project guidance in requests to loopback providers.
通过回环服务检查模型请求中的分层项目规则。
"""

import json
import subprocess

from .fixtures import context_env, encoded
from support.cli import run_cli
from support.loopback import run_scripted
from support.messages import replay, reply, tool
from support.responses import KEY, answer, call, completed


def test_scoped_instructions(mint, root, server):
    project = root / "project"
    common, src, ui, core, unused, updated = (
        "rule-root", "rule-source", "rule-界面", "rule-core", "rule-unused", "rule-revised")
    ci = "rule-actions"
    paths = {common: "AGENTS.md", src: "src/AGENTS.md", ui: "src/ui/AGENTS.md",
             core: "src/core/AGENTS.md", unused: "src/other/AGENTS.md", ci: ".github/AGENTS.md"}
    for marker, name in paths.items():
        path = project / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(marker, encoding="utf-8")
    paths[updated] = paths[ui]
    (project / "src/ui/view.txt").write_text("view-evidence", encoding="utf-8")
    (project / "src/core/data.txt").write_text("core-evidence", encoding="utf-8")

    env = context_env(root, server, MINT_HOME=str(root / "state"))

    def run(*replies, flags=(), error=None, **settings):
        result = run_cli(mint, project, server, *flags, "inspect", env={**env, **settings}, replies=replies)
        assert (result.returncode == 0) == (error is None), result
        if error is not None:
            assert error in result.stderr, result
        for marker in (*paths, KEY):
            assert marker not in result.stdout + result.stderr, result
        return [body for _, _, body in server.calls]

    def check(body, *expected):
        messages = body.get("input", body.get("messages"))
        users = encoded([item["content"] for item in messages if item.get("role") == "user"])
        payload = encoded(body)
        for marker, name in paths.items():
            assert users.count(marker) == payload.count(marker) == int(marker in expected), (marker, body)
            if marker in expected:
                assert name in users, (name, users)
        if common in expected and src in expected:
            assert users.index(common) < users.index(src)
        for leaf in (ui, core, updated):
            if leaf in expected:
                assert users.index(src) < users.index(leaf)

    end = answer("done")
    read = call("view", "read_file", path="src/ui/view.txt")
    search = call("find", "search", path="src/core", pattern="core-evidence")
    listing = call("list", "list_files", path="src/ui")

    # Tool results activate only the requested directory chain, even across repeated parallel calls.
    # 即使多次并发读取，工具结果也只激活目标路径的祖先规则链。
    before, after, repeated = run(completed(listing), completed(read), end)
    check(before, common)
    check(after, common, src, ui)
    check(repeated, common, src, ui)
    batch = [read, search, call("again", "read_file", path="src/ui/view.txt")]
    for workers in ("1", "4"):
        before, after = run(completed(*batch), end, MINT_MAX_PARALLEL_READS=workers)
        check(before, common)
        check(after, common, src, ui, core)
        outputs = [item for item in after["input"] if item.get("type") == "function_call_output"]
        assert [item["call_id"] for item in outputs] == ["view", "find", "again"]
        assert "view-evidence" in outputs[0]["output"] and "core-evidence" in outputs[1]["output"]

    # Explicit project dot paths must reach the next inference with their own guidance.
    # 显式指定的项目点路径应携带适用的规则进入下一次推理。
    (project / ".gitignore").write_text("ignore-evidence\n", encoding="utf-8")
    workflow = ".github/workflows/ci.yml"
    (project / workflow).parent.mkdir()
    (project / workflow).write_text("name: workflow-evidence\n", encoding="utf-8")
    before, after = run(completed(call("ignore", "read_file", path=".gitignore"),
                                  call("workflow", "read_file", path=workflow)), end)
    check(before, common)
    check(after, common, ci)
    outputs = {item["call_id"]: item["output"] for item in after["input"]
               if item.get("type") == "function_call_output"}
    assert "ignore-evidence" in outputs["ignore"] and "workflow-evidence" in outputs["workflow"]

    # Explicit scopes start with the full chain. A saved conversation retains no stale guidance.
    # 显式指定范围时，首个请求就包含完整规则链。保存的会话不会保留过时规则。
    initial, = run(end, flags=("--scope", "src/ui/view.txt", "--session", "review"))
    check(initial, common, src, ui)
    (project / paths[ui]).write_text(updated, encoding="utf-8")
    restored, = run(end, flags=("--scope", "src/ui", "--resume", "review"))
    check(restored, common, src, updated)
    switched, = run(end, flags=("--scope", "src/core", "--resume", "review"))
    check(switched, common, src, core)
    saved, = (root / "state" / "sessions").rglob("*.json")
    snapshot = encoded(json.loads(saved.read_bytes()))
    assert not any(marker in snapshot for marker in paths)

    # A native worker's local rules stay in its own requests. The caller receives the report.
    # 原生子代理自行发现的局部规则只随其请求发送，主代理收到调查报告。
    job = call("job", "delegate_task", task="inspect view")
    parent, child, followup, final = run(completed(job), completed(read), answer("report"), end,
                                        flags=("--delegate",))
    check(parent, common)
    check(child, common)
    check(followup, common, src, updated)
    check(final, common)
    assert "report" in encoded(final["input"])

    for body in run(completed(*batch), end, flags=("--no-project-instructions",)):
        check(body)
    run(flags=("--scope", "src/missing"), error="AGENTS.md")
    local = subprocess.run([mint, "--instructions", "src/ui/view.txt"], cwd=project,
                           env={**env, "MINT_PROVIDER": "invalid"}, capture_output=True, check=True,
                           encoding="utf-8", timeout=5)
    assert "src/ui/AGENTS.md" in local.stdout and "src/core/" not in local.stdout
    assert not any(marker in local.stdout for marker in paths)
    compatible, = run(end, flags=("--scope", "src/ui"), MINT_PROVIDER="openai-compatible",
                      MINT_PRICE_PER_MTOK="0,0,0")
    check(compatible, common, src, updated)

    # Nested rules must still load when the root has no file.
    # 即使根目录没有规则文件，子目录规则也应正常加载。
    (project / paths[common]).unlink()
    block = tool("view", "read_file", path="src/ui/view.txt")
    first, last = run(reply(block, stop="tool_use"), reply({"type": "text", "text": "done"}),
                      MINT_PROVIDER="anthropic")
    check(first)
    check(last, src, updated)
    assert "view-evidence" in replay(last["messages"], [block])[0]["content"]

    # Large new layers remain pinned, subject to both the request budget and the active-set cap.
    # 新发现的大文件规则不可压缩，同时受请求预算和生效规则总量限制。
    (project / paths[ui]).write_text(updated.ljust(16384, "x"), encoding="utf-8")
    before, after = run(completed(read), end, MINT_CONTEXT_BYTES="4096")
    check(before)
    check(after, src, updated)
    assert updated.ljust(16384, "x") in encoded(after)
    run(completed(read), error="input budget exceeded", MINT_TURN_INPUT_TOKENS="7000")
    (project / paths[core]).write_text(core.ljust(16384, "y"), encoding="utf-8")
    run(completed(read, search), error="32 KiB")


if __name__ == "__main__":
    run_scripted(test_scoped_instructions)
