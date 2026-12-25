"""Build OpenAI Responses fixtures and check request and tool replay ordering.
构造 OpenAI Responses 测试数据，检查请求与工具回放顺序。
"""

import json

KEY = "fake-mint-test-key"
REASONING = {"type": "reasoning", "id": "rs_1", "summary": [], "encrypted_content": "opaque"}
CALL = {"type": "function_call", "name": "read_file", "call_id": "call_1",
        "arguments": '{"path":"note.txt"}'}
MESSAGE = {"type": "message", "role": "assistant",
           "content": [{"type": "output_text", "text": "found it"}]}
USAGE = {"input_tokens": 1000, "input_tokens_details": {"cached_tokens": 400},
         "output_tokens": 100, "total_tokens": 1100}


def completed(*items):
    return 200, {"status": "completed", "output": list(items), "usage": USAGE}


def answer(text):
    return completed(dict(MESSAGE, content=[{"type": "output_text", "text": text}]))


def answer_body(text):
    return answer(text)[1]


def call(call_id, name, **params):
    return {"type": "function_call", "name": name, "call_id": call_id,
            "arguments": json.dumps(params)}


def check_request(path, auth, body):
    assert path == "/v1/responses" and auth == f"Bearer {KEY}"
    assert body["store"] is False and body["model"] == "mint-test"
    assert body["max_output_tokens"] == 4096
    assert body["service_tier"] == "default"
    assert isinstance(body["prompt_cache_key"], str) and body["prompt_cache_key"].strip()
    assert not body.get("stream", False)
    assert body["parallel_tool_calls"] == (body.get("tool_choice") != "none")
    assert "reasoning.encrypted_content" in body["include"]
    tools = {t["name"]: t for t in body["tools"] if t["type"] == "function"}
    for name, fields in [("list_files", {"path"}), ("find_files", {"path", "glob", "limit"}),
                         ("read_file", {"path", "offset", "limit"}),
                         ("search", {"path", "pattern", "limit", "case_sensitive", "glob", "regex", "context_lines", "output_mode"})]:
        schema = tools[name]["parameters"]
        assert tools[name]["strict"] is True and schema["type"] == "object"
        assert schema["additionalProperties"] is False
        assert set(schema["properties"]) == set(schema["required"]) == fields
        for field, prop in schema["properties"].items():
            if field in {"offset", "limit", "context_lines"}:
                assert set(prop["type"]) == {"integer", "null"}
            elif field in {"case_sensitive", "regex"}:
                assert set(prop["type"]) == {"boolean", "null"}
            elif field in {"glob", "output_mode"}:
                assert set(prop["type"]) == {"string", "null"}
            else:
                assert prop["type"] == "string"


def check_cached_prefix(calls):
    # The final request may disable tools, but the cacheable prefix must stay identical.
    # 最后一次请求可以禁用工具，但可缓存的前缀必须保持一致。
    for _, _, body in calls:
        for field in ("instructions", "tools", "prompt_cache_key"):
            assert body[field] == calls[0][2][field], field


def check_replay(before, after, items):
    prefix = before + items
    # Replay the entire batch exactly once.
    # 整批输出必须完整回放一次。
    assert after[:len(prefix)] == prefix
    results = after[len(prefix):]
    ids = [item["call_id"] for item in items if item["type"] == "function_call"]
    assert len(results) == len(ids) and all(r["type"] == "function_call_output" for r in results)
    assert [r["call_id"] for r in results] == ids
    return {r["call_id"]: r["output"] for r in results}
