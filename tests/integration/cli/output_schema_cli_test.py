"""Verify --output-schema preflight validation, prompt contract, and JSONL errors.
验证 --output-schema 启动前校验、提示词约束和 JSONL 错误输出。
"""

from functools import partial
import json
import os

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import answer


def parse_jsonl(stdout):
    assert stdout.endswith("\n"), stdout
    lines = stdout.splitlines()
    assert lines, "expected at least one JSONL line"
    return [json.loads(line) for line in lines]


def test_output_schema_cli(mint, root, server):
    schema_path = root / "result.schema.json"
    schema = {
        "type": "object",
        "required": ["ok", "count"],
        "additionalProperties": False,
        "properties": {
            "ok": {"type": "boolean"},
            "count": {"type": "integer", "minimum": 0},
        },
    }
    schema_path.write_text(json.dumps(schema), encoding="utf-8")

    env = responses_env(root, server)
    run = partial(run_cli, mint, root, server, env=env, timeout=15)

    # Valid JSON response passes in plain and --json modes.
    # 合法 JSON 回答在普通模式和 --json 模式下均可通过校验。
    ok_plain = run("--output-schema", str(schema_path), "report",
                   replies=[answer('{"ok":true,"count":3}')])
    assert ok_plain.returncode == 0 and json.loads(ok_plain.stdout) == {"ok": True, "count": 3}, ok_plain
    assert "JSON Schema" in server.calls[0][2]["instructions"]
    assert server.calls[0][2]["text"]["format"] == {
        "type": "json_schema",
        "name": "mint_output",
        "schema": schema,
        "strict": True,
    }, server.calls[0][2]

    # Non-strict schema omits additionalProperties:false so API strict flag must be false.
    # 非严格 Schema 未设置 additionalProperties:false，请求体中的 strict 必须为 false。
    loose_path = root / "loose.schema.json"
    loose_schema = {"type": "object", "properties": {"note": {"type": "string"}}}
    loose_path.write_text(json.dumps(loose_schema), encoding="utf-8")
    ok_loose = run("--output-schema", str(loose_path), "report", replies=[answer('{"note":"hi"}')])
    assert ok_loose.returncode == 0, ok_loose
    assert server.calls[0][2]["text"]["format"]["strict"] is False, server.calls[0][2]

    ok_json = run("--json", "--output-schema", str(schema_path), "report",
                  replies=[answer('{"ok":false,"count":0}')])
    assert ok_json.returncode == 0 and ok_json.stderr == "", ok_json
    ok_records = parse_jsonl(ok_json.stdout)
    assert ok_records[-1]["type"] == "result" and ok_records[-1]["status"] == "completed"
    assert json.loads(ok_records[-1]["answer"]) == {"ok": False, "count": 0}

    # Automatic single repair turn corrects fenced JSON and succeeds.
    # 自动发起一次修复轮次，将带代码围栏的 JSON 修正为合法输出并成功返回。
    repaired = run("--output-schema", str(schema_path), "report",
                   replies=[answer('```json\n{"ok":true,"count":1}\n```'),
                            answer('{"ok":true,"count":1}')])
    assert repaired.returncode == 0 and json.loads(repaired.stdout) == {"ok": True, "count": 1}, repaired
    assert len(server.calls) == 2 and "did not match the required JSON Schema" in json.dumps(server.calls[1][2])

    # Persistent invalid JSON and schema mismatch fail with exit code 1 after repair retry.
    # 修复重试后仍为非法 JSON 或不符合 Schema 的回答以退出码 1 失败。
    bad_plain = run("--output-schema", str(schema_path), "report",
                    replies=[answer('```json\n{"ok":true,"count":1}\n```'),
                             answer('still not json')])
    assert bad_plain.returncode == 1 and bad_plain.stdout == "", bad_plain
    assert "Output schema validation failed" in bad_plain.stderr and len(server.calls) == 2

    bad_json = run("--json", "--output-schema", str(schema_path), "report",
                   replies=[answer('{"ok":true,"count":-1}'),
                            answer('{"ok":true,"count":-2}')])
    assert bad_json.returncode == 1, bad_json
    bad_records = parse_jsonl(bad_json.stdout)
    final = bad_records[-1]
    assert final["type"] == "result" and final["status"] == "failed" and final["answered"] is False
    assert "Output schema validation failed" in final["error"]
    assert next(e for e in bad_records if e["type"] == "turn_finished")["status"] == "failed", bad_records

    # A rejected draft must not become history or advance a named session.
    # 校验未通过的草稿不能写入历史，也不能推进已命名会话。
    assert run("--session", "checked", "first", replies=[answer("accepted")]).returncode == 0
    saved, = (root / ".mint" / "sessions").rglob("*.json")
    before = saved.read_bytes()
    rejected = run("--resume", "checked", "--output-schema", str(schema_path), "bad",
                   replies=[answer("discard-this-draft"), answer("still-invalid")])
    assert rejected.returncode == 1 and saved.read_bytes() == before, rejected
    assert run("--resume", "checked", "continue", replies=[answer("done")]).returncode == 0
    assert "discard-this-draft" not in json.dumps(server.calls[0][2])

    # Missing or invalid schema fails locally before any provider request.
    # 缺失或非法的 Schema 文件在发送任何模型请求前本地失败。
    missing = run("--output-schema", str(root / "missing.json"), "report")
    assert missing.returncode == 1 and not server.calls, missing

    bad_schema = root / "bad.schema.json"
    bad_schema.write_text('{"type":"unknown"}', encoding="utf-8")
    invalid = run("--json", "--output-schema", str(bad_schema), "report")
    assert invalid.returncode == 1 and not server.calls, invalid
    assert parse_jsonl(invalid.stdout)[-1]["type"] == "error"

    if hasattr(os, "symlink"):
        link = root / "link.schema.json"
        try:
            os.symlink(schema_path, link)
        except OSError:
            pass
        else:
            symlinked = run("--output-schema", str(link), "report")
            assert symlinked.returncode == 1 and not server.calls, symlinked


if __name__ == "__main__":
    run_scripted(test_output_schema_cli)
