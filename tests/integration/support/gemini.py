"""Build native Gemini responses for local tests.
为本地测试构造原生 Gemini 响应。
"""

USAGE = {"promptTokenCount": 1000, "cachedContentTokenCount": 400,
         "candidatesTokenCount": 60, "thoughtsTokenCount": 40, "totalTokenCount": 1100}


def reply(*parts, usage=USAGE, reason="STOP"):
    candidate = {"finishReason": reason, "content": {"role": "model", "parts": list(parts)}}
    return 200, {"candidates": [candidate], "usageMetadata": usage}


def read(name, **extra):
    return {"functionCall": {"name": "read_file", "args": {"path": name}, **extra}}
