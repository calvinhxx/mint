"""Verify read-only stdio LSP client framing, tools, URI filtering, env isolation, timeout, and delegation.
验证只读标准输入输出 LSP 客户端的帧协议、工具、URI 过滤、环境变量隔离、超时和委派隔离。
"""

from functools import partial
import json
import os
import shlex
import sys

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import MESSAGE, call, check_replay, completed


LSP_SERVER_SCRIPT = r"""
import json
import os
import sys
import time
from urllib.parse import unquote

def read_msg():
    headers = {}
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            return None
        if line in (b"\r\n", b"\n"):
            break
        key, val = line.decode("ascii").split(":", 1)
        headers[key.strip().lower()] = val.strip()
    length = int(headers["content-length"])
    body = sys.stdin.buffer.read(length)
    return json.loads(body.decode("utf-8"))

def send_msg(obj):
    data = json.dumps(obj).encode("utf-8")
    sys.stdout.buffer.write(f"Content-Length: {len(data)}\r\n\r\n".encode("ascii") + data)
    sys.stdout.buffer.flush()

root_uri = ""
did_change_count = 0
while True:
    msg = read_msg()
    if msg is None:
        break
    method = msg.get("method")
    msg_id = msg.get("id")
    if method == "initialize":
        root_uri = msg["params"]["rootUri"]
        assert root_uri.startswith("file:///") and unquote(root_uri).endswith("/中文 项目"), root_uri
        if os.name == "nt":
            # Some servers encode the drive separator and lowercase the drive on responses.
            # 部分服务会在响应中编码盘符分隔符，并将盘符改为小写。
            assert root_uri[9] == ":", root_uri
            root_uri = root_uri[:8] + root_uri[8].lower() + "%3A" + root_uri[10:]
        use_pull = "--pull-diag" in sys.argv[1:]
        caps = {"diagnosticProvider": True} if use_pull else {}
        send_msg({"jsonrpc": "2.0", "id": msg_id, "result": {"capabilities": caps}})
    elif method == "textDocument/didOpen" and "--versioned" in sys.argv:
        doc = msg["params"]["textDocument"]
        if doc["uri"].endswith("pending.cpp"):
            continue
        report = [] if doc["uri"].endswith("clean.cpp") else [{"severity": 1, "message": "version one"}]
        send_msg({"jsonrpc": "2.0", "method": "textDocument/publishDiagnostics", "params": {
            "uri": doc["uri"], "version": doc["version"], "diagnostics": report}})
    elif method == "initialized" or method == "textDocument/didOpen" or method == "textDocument/didClose":
        continue
    elif method == "textDocument/didChange":
        did_change_count += 1
        if "--versioned" in sys.argv:
            doc = msg["params"]["textDocument"]
            send_msg({"jsonrpc": "2.0", "method": "textDocument/publishDiagnostics", "params": {
                "uri": doc["uri"], "version": doc["version"] - 1,
                "diagnostics": [{"severity": 1, "message": "stale push"}]}})
        continue
    elif method == "textDocument/didSave":
        if "--pull-diag" not in sys.argv[1:] and "--versioned" not in sys.argv:
            send_msg({"jsonrpc": "2.0", "method": "textDocument/publishDiagnostics", "params": {
                "uri": msg["params"]["textDocument"]["uri"],
                "diagnostics": [{"range": {"start": {"line": 0, "character": 0}}, "severity": 1, "message": "after save check"}]
            }})
        continue
    elif method == "textDocument/diagnostic":
        send_msg({"jsonrpc": "2.0", "id": msg_id, "result": {
            "kind": "full",
            "items": [{"range": {"start": {"line": 0, "character": 28}}, "severity": 2, "message": "pulled diag"}],
        }})
    elif method == "textDocument/documentSymbol":
        # Send server-initiated requests (client/registerCapability + workspace/configuration) and publishDiagnostics.
        # 应答前先发服务端请求与诊断通知，验证配置数组应答、防死锁和诊断缓存。
        send_msg({"jsonrpc": "2.0", "id": 999, "method": "client/registerCapability", "params": {}})
        ack = read_msg()
        assert ack and ack.get("id") == 999 and ack.get("result") is None
        send_msg({"jsonrpc": "2.0", "id": 1000, "method": "workspace/configuration",
                  "params": {"items": [{"section": "a"}, {"section": "b"}]}})
        cfg_ack = read_msg()
        assert cfg_ack and cfg_ack.get("id") == 1000 and cfg_ack.get("result") == [None, None], cfg_ack
        send_msg({"jsonrpc": "2.0", "method": "textDocument/publishDiagnostics", "params": {
            "uri": root_uri + "/sample.cpp",
            "diagnostics": [{"range": {"start": {"line": 1, "character": 2}}, "severity": 1, "message": "missing impl"}]
        }})
        send_msg({"jsonrpc": "2.0", "id": msg_id, "result": [
            {"name": "Widget", "kind": 5, "selectionRange": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 6}},
             "children": [{"name": "render", "kind": 6, "selectionRange": {"start": {"line": 1, "character": 4}, "end": {"line": 1, "character": 10}}}]}
        ]})
    elif method == "workspace/symbol":
        if "--no-symbols" in sys.argv:
            send_msg({"jsonrpc": "2.0", "id": msg_id, "error": {"code": -32601, "message": "unsupported"}})
            continue
        send_msg({"jsonrpc": "2.0", "id": msg_id, "result": [
            {"name": "Widget", "kind": 5, "location": {"uri": root_uri + "/sample.cpp", "range": {"start": {"line": 0, "character": 0}}}},
            {"name": "ExternalSym", "kind": 12, "location": {"uri": "file:///etc/passwd", "range": {"start": {"line": 0, "character": 0}}}},
        ]})
    elif method == "textDocument/definition":
        send_msg({"jsonrpc": "2.0", "id": msg_id, "result": [
            {"uri": root_uri + "/sample.cpp", "range": {"start": {"line": 0, "character": 4}}},
            {"uri": "file:///etc/passwd", "range": {"start": {"line": 0, "character": 0}}},
        ]})
    elif method == "textDocument/references":
        send_msg({"jsonrpc": "2.0", "id": msg_id, "result": [
            {"uri": root_uri + "/sample.cpp", "range": {"start": {"line": 1, "character": 2}}},
        ]})
    elif method == "textDocument/hover":
        pos = msg["params"]["position"]
        if pos["line"] == 2:
            time.sleep(5)
        leaked = "OPENAI_API_KEY" in os.environ
        send_msg({"jsonrpc": "2.0", "id": msg_id, "result": {
            "contents": {"kind": "plaintext", "value": f"hover-ok leaked={leaked} changes={did_change_count} ch={pos['character']}"}
        }})
    elif method == "shutdown":
        send_msg({"jsonrpc": "2.0", "id": msg_id, "result": None})
    elif method == "exit":
        break
"""


def test_lsp_cli(mint, home, server):
    root = home / "中文 项目"
    root.mkdir()
    (root / "sample.cpp").write_text("struct Widget {\n  void render();\n  int slow;\n};\n", encoding="utf-8")
    script = root / "LSP server.py"
    script.write_text(LSP_SERVER_SCRIPT, encoding="utf-8")
    lsp_cmd = f"{shlex.quote(sys.executable)} {shlex.quote(str(script))}"

    env = responses_env(home, server, PATH=os.environ.get("PATH", os.defpath))
    run = partial(run_cli, mint, root, server, env=env, timeout=20)

    def edit(command, prompt, path, preview, *actions):
        replies = [completed(action) for action in actions] + [completed(MESSAGE)]
        if os.name == "nt":
            # A pipe cannot grant interactive approval. Authorize only this one edit through user settings.
            # 管道不能授予交互式批准，仅在用户设置中允许本次指定的编辑。
            state = home / "state"
            state.mkdir(exist_ok=True)
            (state / "settings.json").write_text(json.dumps({"permissions": {"allow_edits": [path]}}),
                                                  encoding="utf-8")
            result = run("--edit", "--permission-mode", "rules", "--lsp-server", command, prompt,
                         replies=replies, extra_env={"MINT_HOME": str(state)})
            assert result.returncode == 0 and result.stdout == "found it\n", result
        else:
            from support.terminal import read_until, send_line, terminal, terminal_process

            server.calls, server.replies = [], replies
            with terminal() as (master, slave), terminal_process([mint, "--edit", "--lsp-server", command],
                                                                 root, env, slave) as proc:
                read_until(master)
                send_line(master, prompt)
                prompt_out = read_until(master, "[y/N")
                assert preview in prompt_out, prompt_out
                send_line(master, "y")
                done_out = read_until(master)
                assert "found it" in done_out, done_out
                send_line(master, "/exit")
                assert proc.wait(timeout=5) == 0
        assert preview in (root / path).read_text(encoding="utf-8")

    calls = [
        call("s1", "lsp_document_symbols", path="sample.cpp"),
        call("s2", "lsp_workspace_symbols", query="Widget"),
        call("s3", "lsp_definition", path="sample.cpp", line=2, column=8),
        call("s4", "lsp_references", path="sample.cpp", line=1, column=8, include_declaration=True),
        call("s5", "lsp_hover", path="sample.cpp", line=1, column=8),
        call("s6", "lsp_diagnostics", path="sample.cpp"),
    ]
    res = run("--lsp-server", lsp_cmd, "inspect symbols", replies=[completed(*calls), completed(MESSAGE)])
    assert res.returncode == 0 and res.stdout == "found it\n", res
    first, second = [body for _, _, body in server.calls]
    assert {"lsp_document_symbols", "lsp_workspace_symbols", "lsp_definition",
            "lsp_references", "lsp_hover", "lsp_diagnostics"} <= {t["name"] for t in first["tools"]}
    outputs = check_replay(first["input"], second["input"], calls)
    assert "Widget::render" in outputs["s1"], outputs["s1"]
    assert "sample.cpp:1:1" in outputs["s2"] and "/etc/passwd" not in outputs["s2"] and "1 external" in outputs["s2"]
    assert "sample.cpp:1:5" in outputs["s3"] and "/etc/passwd" not in outputs["s3"] and "1 external" in outputs["s3"]
    assert "sample.cpp:2:3" in outputs["s4"], outputs["s4"]
    assert outputs["s5"] == "hover-ok leaked=False changes=0 ch=7", outputs["s5"]
    assert "2:3 [error] missing impl" in outputs["s6"], outputs["s6"]

    # A first push-only query distinguishes a pending report from a confirmed empty list.
    # 首次查询纯推送服务时，要区分报告尚未到达与已确认没有诊断。
    for path in ("pending.cpp", "clean.cpp", "versions.cpp"):
        (root / path).write_text("int old;\n", encoding="utf-8")
    initial = [call(name, "lsp_diagnostics", path=name + ".cpp") for name in ("versions", "clean", "pending")]
    versioned = lsp_cmd + " --versioned"
    res = run("--lsp-server", versioned, "diagnose", replies=[completed(*initial), completed(MESSAGE)])
    assert res.returncode == 0, res.stderr
    first, second = [body for _, _, body in server.calls]
    reports = check_replay(first["input"], second["input"], initial)
    assert "[error] version one" in reports["versions"], reports
    assert "No diagnostics reported" in reports["clean"], reports
    assert "Diagnostics pending" in reports["pending"], reports

    # After an edit, neither the previous cached error nor a late report for that revision may survive.
    # 文件修改后，旧版本的缓存错误和延迟送达的旧版本诊断都应舍弃。
    update = call("upgrade", "edit_file", path="versions.cpp", old_text="int old;", new_text="int fresh;")
    edit(versioned, "fix the error", "versions.cpp", "int fresh;", initial[0], update)
    changed, = [item["output"] for item in server.calls[2][2]["input"]
                if item.get("type") == "function_call_output" and item["call_id"] == "upgrade"]
    assert "diagnostics pending" in changed and "version one" not in changed and "stale push" not in changed, changed

    slow = call("t1", "lsp_hover", path="sample.cpp", line=3, column=3)
    timed_out = run("--lsp-server", lsp_cmd, "wait",
                    replies=[completed(slow), completed(MESSAGE)],
                    extra_env={"MINT_LSP_TIMEOUT_SECONDS": "1"})
    assert timed_out.returncode == 0 and timed_out.stdout == "found it\n", timed_out
    slow_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [slow])
    assert slow_out["t1"].startswith("Tool error:") and "Timed out" in slow_out["t1"], slow_out

    job = call("j1", "delegate_task", task="inspect repo")
    delegated = run("--delegate", "--lsp-server", lsp_cmd, "check",
                    replies=[completed(job), completed(MESSAGE), completed(MESSAGE)])
    assert delegated.returncode == 0 and delegated.stdout == "found it\n", delegated
    parent, child, _ = [body for _, _, body in server.calls]
    assert "lsp_definition" in {t["name"] for t in parent["tools"]}
    assert {t["name"] for t in child["tools"]} == {"list_files", "find_files", "read_file", "search"}

    # Multi-LSP extension routing configured in .mint/settings.json.
    # 通过 .mint/settings.json 验证多语言 LSP 按文件扩展名路由。
    (root / "中文 helper.py").write_text("def greet():\n    return 1\n", encoding="utf-8")
    py_script = root / "py_lsp_server.py"
    py_script.write_text(
        LSP_SERVER_SCRIPT.replace("hover-ok leaked={leaked} changes={did_change_count}", "py-hover-ok"),
        encoding="utf-8",
    )
    (root / ".mint").mkdir(exist_ok=True)
    (root / ".mint" / "settings.json").write_text(json.dumps({
        "lsp_servers": {
            "cpp": {"command": [sys.executable, str(script)], "extensions": [".cpp"]},
            "py": {"command": [sys.executable, str(py_script), "--no-symbols"], "extensions": [".py"]},
        }
    }), encoding="utf-8")
    r_calls = [
        call("rc", "lsp_hover", path="sample.cpp", line=1, column=8),
        call("rp", "lsp_hover", path="中文 helper.py", line=1, column=5),
        call("rs", "lsp_workspace_symbols", query="Widget"),
    ]
    routed = run("--trust-project", "route lsp", replies=[completed(*r_calls), completed(MESSAGE)])
    assert routed.returncode == 0 and routed.stdout == "found it\n", routed
    r_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], r_calls)
    assert r_out["rc"] == "hover-ok leaked=False changes=0 ch=7", r_out
    assert r_out["rp"] == "py-hover-ok ch=4", r_out
    assert "Partial LSP results: 1/2" in r_out["rs"] and "sample.cpp:1:1" in r_out["rs"], r_out
    (root / ".mint" / "settings.json").unlink()

    # Auto-sync diagnostics appended after edit_file via didOpen/didChange + didSave.
    # edit_file 成功后自动同步 didOpen/didChange 与 didSave 并附加 [LSP diagnostics]。
    edit_call = call("ed1", "edit_file", path="sample.cpp", old_text="int slow;", new_text="int fast;")
    edit(lsp_cmd, "rename slow", "sample.cpp", "int fast;", edit_call)
    e_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [edit_call])
    assert "[LSP diagnostics]" in e_out["ed1"] and "after save check" in e_out["ed1"], e_out

    # UTF-16 column conversion (emoji + CJK) and LSP 3.17 pull diagnostics.
    # UTF-16 列号换算（emoji 与中文）以及 LSP 3.17 拉取式诊断。
    (root / "unicode.cpp").write_text('const char* s = "🌱你好"; int target = 1;\n', encoding="utf-8")
    pull_cmd = f"{lsp_cmd} --pull-diag"
    u_calls = [
        call("uh", "lsp_hover", path="unicode.cpp", line=1, column=28),
        call("ud", "lsp_diagnostics", path="unicode.cpp"),
    ]
    pull_res = run("--lsp-server", pull_cmd, "pull diag",
                   replies=[completed(*u_calls), completed(MESSAGE)])
    assert pull_res.returncode == 0 and pull_res.stdout == "found it\n", pull_res
    u_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], u_calls)
    assert "ch=28" in u_out["uh"], u_out["uh"]
    assert "1:28 [warning] pulled diag" in u_out["ud"], u_out["ud"]

    u_edit = call("ed2", "edit_file", path="unicode.cpp", old_text="target = 1;", new_text="target = 2;")
    edit(pull_cmd, "update target", "unicode.cpp", "target = 2;", u_edit)
    ue_out = check_replay(server.calls[0][2]["input"], server.calls[1][2]["input"], [u_edit])
    assert "[LSP diagnostics]" in ue_out["ed2"] and "1:28 [warning] pulled diag" in ue_out["ed2"], ue_out


if __name__ == "__main__":
    run_scripted(test_lsp_cli)
