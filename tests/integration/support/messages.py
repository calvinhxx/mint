"""Build Anthropic Messages fixtures and check content blocks and tool results.
构造 Anthropic Messages 测试数据，检查内容块与工具结果。
"""


def reply(*blocks, stop="end_turn", output=100):
    usage = {"input_tokens": 400, "cache_creation_input_tokens": 200,
             "cache_read_input_tokens": 400, "output_tokens": output}
    return 200, {"id": "msg_mock", "type": "message", "role": "assistant", "model": "claude-test",
                 "content": list(blocks), "stop_reason": stop, "stop_sequence": None, "usage": usage}


def tool(identifier, name, **args):
    return {"type": "tool_use", "id": identifier, "name": name, "input": args}


def text(content):
    if isinstance(content, str):
        return content
    return "".join(block["text"] for block in content if block["type"] == "text")


def replay(messages, blocks):
    assistant, results = messages[-2:]
    assert assistant == {"role": "assistant", "content": blocks}
    assert results["role"] == "user"
    items = results["content"]
    assert all(item["type"] == "tool_result" for item in items)
    assert [item["tool_use_id"] for item in items] == [b["id"] for b in blocks if b["type"] == "tool_use"]
    return items


def mixed_reply(*blocks):
    stop = "tool_use" if blocks[-1]["type"] == "tool_use" else "end_turn"
    return 200, {"type": "message", "role": "assistant", "id": "msg_1", "model": "claude-test",
                 "content": blocks, "stop_reason": stop, "stop_sequence": None,
                 "usage": {"input_tokens": 300, "cache_read_input_tokens": 200,
                           "cache_creation_input_tokens": 100, "output_tokens": 50}}
