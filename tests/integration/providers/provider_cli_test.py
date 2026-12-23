"""Check role-specific model routing and pricing against two loopback providers.
用两个本地回环服务验证主代理和子代理的模型路由与独立计费。
"""

import json
import subprocess

from support.cli import responses_env
from support.loopback import Endpoint, run_scripted
from support.responses import CALL, KEY, MESSAGE, REASONING, answer, call, check_replay, completed


def test_providers(mint, root, parent, child):
    child_key = "mock-worker-key"
    env = responses_env(root, parent, OPENAI_MODEL="parent-env")
    worker = {"MINT_SUBAGENT_MODEL": "child-env", "MINT_SUBAGENT_PRICE_PER_MTOK": "1,0.5,2"}
    remote = {**worker, "MINT_SUBAGENT_API_KEY": child_key,
              "MINT_SUBAGENT_BASE_URL": f"http://127.0.0.1:{child.server_port}/worker"}
    (root / "note.txt").write_text("child-evidence", encoding="utf-8")
    task = call("job", "delegate_task", task="inspect note.txt")
    start, report, end = completed(REASONING, task), answer("child-report"), completed(MESSAGE)

    def run(main=(), sub=(), *, args=("--delegate",), fail=False, **settings):
        parent.calls, parent.replies = [], list(main)
        child.calls, child.replies = [], list(sub)
        result = subprocess.run([mint, *args, "parent-question"], cwd=root, env={**env, **settings},
                                input="", encoding="utf-8", capture_output=True, timeout=10)
        assert (result.returncode != 0) == fail, result.stderr
        assert result.stdout == ("" if fail else "found it\n")
        for server, replies in ((parent, main), (child, sub)):
            assert len(server.calls) == len(replies) and not server.replies, result.stderr
        bodies = [body for _, _, body in parent.calls + child.calls]
        for secret in (KEY, child_key):
            assert secret not in result.stderr and secret not in str(bodies)
        assert all(item not in result.stderr for item in ("child-report", "child-evidence", "child-error"))
        return result.stderr

    def routes(server, path, models, keys):
        assert [(p, auth, body["model"]) for p, auth, body in server.calls] == [
            (path + "/responses", "Bearer " + key, model) for model, key in zip(models, keys)]
        return [body for _, _, body in server.calls]

    # A provider default is omitted. Only an explicit opt-out serializes as "none".
    # 使用服务商默认值时省略参数，只有显式关闭才发送 "none"。
    run([end], args=("--model", "gpt-6-luna"))
    assert "reasoning" not in parent.calls[0][2]
    for model, effort in (("gpt-5", "minimal"), ("gpt-5.4", "off"), ("gpt-5.4", "xhigh"),
                          ("gpt-6-luna", "max")):
        run([end], args=("--model", model, "--reasoning-effort", effort))
        assert parent.calls[0][2]["reasoning"] == {"effort": "none" if effort == "off" else effort}

    # An unspecified child inherits the effective parent, including a command-line override.
    # 未指定子代理配置时，继承命令行覆盖后的主代理配置。
    log = run([start, report, end], args=("--model", "chosen", "--delegate"))
    routes(parent, "/v1", ["chosen"] * 3, [KEY] * 3)
    assert "$0.002790" in log

    # A different model can share the endpoint and key. A separate key also works on that endpoint.
    # 不同模型可以共用服务地址和密钥。同一地址也支持单独指定子代理密钥。
    for override in ({}, {"MINT_SUBAGENT_API_KEY": child_key}):
        log = run([start, report, end], **worker, **override)
        routes(parent, "/v1", ["parent-env", "child-env", "parent-env"],
               [KEY, child_key if override else KEY, KEY])
        assert "$0.002860" in log

    # Two $0.000930 parent requests and two $0.001000 child requests share one total.
    # 主代理两次请求各 0.000930 美元，子代理两次请求各 0.001000 美元，共享同一总额度。
    child_replay = dict(REASONING, encrypted_content="child-only-replay")
    args = ("--subagent-model", "child-flag", "--delegate", "--model", "parent-flag")
    log = run([start, end], [completed(child_replay, CALL), report], args=args, **remote)
    first, last = routes(parent, "/v1", ["parent-flag"] * 2, [KEY] * 2)
    read, followup = routes(child, "/worker", ["child-flag"] * 2, [child_key] * 2)
    assert first["prompt_cache_key"] == last["prompt_cache_key"] != read["prompt_cache_key"]
    assert read["input"] == [{"role": "user", "content": "inspect note.txt"}]
    assert check_replay(read["input"], followup["input"], [child_replay, CALL]) == {
        "call_1": "1: child-evidence\n"}
    assert check_replay(first["input"], last["input"], [REASONING, task]) == {"job": "child-report"}
    for field in ("parent-flag", "child-flag", "Requests 4/8", "Includes 2 subagent",
                  "Input 4000/100000", "Cached 1600 (40.0%)", "Output 400/8192", "$0.003860"):
        assert field in log, log

    # A rejected child request cannot be retried on the parent's connection.
    # 子代理请求失败时，不得改用主代理连接重试。
    log = run([start], [(401, {"error": "child-error"})], fail=True, **remote)
    assert "401" in log and "usage unconfirmed" in log
    routes(child, "/worker", ["child-env"], [child_key])
    costly = {**remote, "MINT_SUBAGENT_PRICE_PER_MTOK": "100,0,2"}
    log = run([start], fail=True, MINT_TURN_USD="0.01", **costly)
    assert "cost budget" in log and "Requests 1/8" in log

    # Incomplete or malformed child configuration must fail before the first paid request.
    # 子代理配置不完整或格式错误时，应在首次计费请求前终止。
    for bad in ({"MINT_SUBAGENT_MODEL": "other"},
                {"MINT_SUBAGENT_BASE_URL": remote["MINT_SUBAGENT_BASE_URL"], "MINT_SUBAGENT_API_KEY": child_key},
                {**worker, "MINT_SUBAGENT_BASE_URL": remote["MINT_SUBAGENT_BASE_URL"]},
                {**remote, "MINT_SUBAGENT_API_KEY": ""},
                {**remote, "MINT_SUBAGENT_BASE_URL": remote["MINT_SUBAGENT_BASE_URL"] + "?q=1"},
                {**worker, "MINT_SUBAGENT_PRICE_PER_MTOK": "1,2,3"},
                {**worker, "MINT_SUBAGENT_MODEL": ""}):
        run(fail=True, **bad)
    run(args=("--subagent-model", "other"), fail=True, **worker)
    run([end], args=(), MINT_SUBAGENT_MODEL="", MINT_SUBAGENT_PRICE_PER_MTOK="invalid")
    assert "delegate_task" not in {tool["name"] for tool in parent.calls[0][2]["tools"]}
    for bad_args in (("--model", "--delegate"), ("--model", ""), ("--model", "x", "--model", "y"),
                     ("--delegate", "--subagent-model", "bad\nmodel"), ("--models", "other")):
        run(args=bad_args, fail=True)

    # Local inspection requires neither credentials nor a server. Avoid logging endpoint paths.
    # 本地检查无需凭据或网络请求。输出中不能出现服务地址路径。
    offline = {key: value for key, value in env.items() if key in ("HOME", "SystemRoot")}
    result = subprocess.run([mint, "--delegate", "--model", "gpt-6.2-sol", "--subagent-model",
                             "gpt-6-luna", "--models"], cwd=root, env=offline, input="",
                            encoding="utf-8", capture_output=True, timeout=5)
    assert result.returncode == 0 and not result.stderr
    assert "gpt-6.2-sol" in result.stdout and "2.000,0.100,10.000,2.500" in result.stdout
    assert "gpt-6-luna" in result.stdout and "0.100,0.010,0.500,0.125" in result.stdout
    assert "same endpoint" in result.stdout
    result = subprocess.run([mint, "--delegate", "--models"], cwd=root, env={**env, **remote}, input="",
                            encoding="utf-8", capture_output=True, timeout=5)
    assert result.returncode == 0 and "separate endpoint" in result.stdout and not result.stderr
    assert all(token not in result.stdout for token in (KEY, child_key, "/worker", "127.0.0.1"))
    assert not parent.calls and not child.calls

    # Snapshots belong to the parent's endpoint and never select a model or grant delegation.
    # 会话快照绑定主代理的服务地址，不能决定模型选择或授予委派权限。
    run([start, end], [report], args=("--delegate", "--session", "routing"), **remote)
    saved, = (root / ".mint" / "sessions").rglob("*.json")
    snapshot = saved.read_text(encoding="utf-8")
    assert not any(value in snapshot for value in (KEY, child_key, "parent-env", "child-env", "child-report"))
    assert "endpoint_id" in json.loads(snapshot)
    run([end], args=("--resume", "routing", "--model", "new-parent"))
    body = parent.calls[0][2]
    assert body["model"] == "new-parent" and body["input"][-2]["content"] == "found it"
    assert "delegate_task" not in {item["name"] for item in body["tools"]}
    run(args=("--resume", "routing"), fail=True, OPENAI_BASE_URL=remote["MINT_SUBAGENT_BASE_URL"])


if __name__ == "__main__":
    run_scripted(test_providers, Endpoint, Endpoint)
