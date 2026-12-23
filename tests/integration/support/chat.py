"""Build Chat Completions replies and tool calls for loopback scenarios.
为回环测试构造 Chat Completions 回复和工具调用。
"""

USAGE = {"prompt_tokens": 1000, "prompt_tokens_details": {"cached_tokens": 400},
         "completion_tokens": 100, "total_tokens": 1100}


def chat_reply(content=None, *, tool_calls=None, finish="stop", refusal=None, reasoning=None, usage=USAGE):
    message = {"role": "assistant", "content": content}
    if refusal is not None:
        message["refusal"] = refusal
    if reasoning is not None:
        message["reasoning_content"] = reasoning
    if tool_calls is not None:
        message["tool_calls"] = tool_calls
    return 200, {"choices": [{"index": 0, "message": message, "finish_reason": finish}], "usage": usage}


def chat_call(call_id, name, arguments):
    return {"id": call_id, "type": "function", "function": {"name": name, "arguments": arguments}}
