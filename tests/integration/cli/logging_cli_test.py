"""Verify CLI spdlog integration, stderr cleanliness, and privacy boundaries.
验证 CLI 的 spdlog 集成、stderr 洁净度以及隐私边界。
"""


from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import CALL, KEY, REASONING, answer, completed


def test_logging_cli(mint, root, server):
    project = root / "project"
    home = root / "home"
    mint_home = root / "state"
    for folder in (project, home, mint_home):
        folder.mkdir()

    secret_file = "private-note-body-918"
    secret_prompt = "secret-prompt-marker-731"
    secret_answer = "secret-answer-marker-504"
    (project / "note.txt").write_text(secret_file, encoding="utf-8")

    def run(*args, replies=(), key=KEY, extra_env=None):
        env = responses_env(home, server, MINT_HOME=str(mint_home), MINT_MODELS_DEV="off", OPENAI_API_KEY=key)
        result = run_cli(mint, project, server, *args, env=env, replies=replies, extra_env=extra_env, timeout=15)
        assert KEY not in result.stdout + result.stderr
        return result

    # Default run: zero files created under MINT_HOME and no [mint] lines on stderr.
    # 默认运行：MINT_HOME 下不创建文件，且 stderr 不输出 [mint] 日志行。
    quiet = run(secret_prompt, replies=[answer(secret_answer)])
    assert quiet.returncode == 0 and quiet.stdout.strip() == secret_answer, quiet
    assert "[mint]" not in quiet.stderr, quiet.stderr
    assert not any(p.is_file() for p in mint_home.rglob("*"))

    # SPDLOG_FILE alone: auto-creates parent dir, keeps stderr clean, writes info+ anchors only.
    # 仅设置 SPDLOG_FILE：自动创建父目录，保持 stderr 干净，仅写入 info 及以上锚点。
    info_log = root / "logs" / "mint.log"
    file_only = run(secret_prompt, replies=[completed(REASONING, CALL), answer(secret_answer)],
                    extra_env={"SPDLOG_FILE": str(info_log)})
    assert file_only.returncode == 0 and file_only.stdout.strip() == secret_answer, file_only
    assert "[mint]" not in file_only.stderr, file_only.stderr
    info_text = info_log.read_text(encoding="utf-8")
    for expected in ("[cli] startup", "[runtime] turn_started", "[runtime] turn_finished", "[cli] exit"):
        assert expected in info_text, info_text
    assert "[debug]" not in info_text, info_text
    for secret in (KEY, secret_prompt, secret_file, secret_answer):
        assert secret not in info_text, f"leaked {secret!r} in log"

    # SPDLOG_LEVEL=debug + SPDLOG_FILE: records inference and tool events without leaking content.
    # SPDLOG_LEVEL=debug + SPDLOG_FILE：记录推理与工具事件，且不泄露正文或密钥。
    debug_log = root / "debug-logs" / "mint.log"
    debug_run = run(secret_prompt, replies=[completed(REASONING, CALL), answer(secret_answer)],
                    extra_env={"SPDLOG_LEVEL": "debug", "SPDLOG_FILE": str(debug_log)})
    assert debug_run.returncode == 0 and debug_run.stdout.strip() == secret_answer, debug_run
    assert "[mint]" not in debug_run.stderr, debug_run.stderr
    debug_text = debug_log.read_text(encoding="utf-8")
    for expected in ("[debug]", "[runtime] inference_started", "[runtime] inference_finished",
                     "[runtime] tool_started", "[runtime] tool_finished", "name=read_file"):
        assert expected in debug_text, debug_text
    for secret in (KEY, secret_prompt, secret_file, secret_answer):
        assert secret not in debug_text, f"leaked {secret!r} in debug log"

    # SPDLOG_LEVEL=debug without SPDLOG_FILE: writes debug logs to stderr and nothing to disk.
    # 仅设置 SPDLOG_LEVEL=debug：向 stderr 输出调试日志，且不写入磁盘。
    stderr_run = run(secret_prompt, replies=[answer(secret_answer)],
                     extra_env={"SPDLOG_LEVEL": "debug"})
    assert stderr_run.returncode == 0 and stderr_run.stdout.strip() == secret_answer, stderr_run
    assert "[mint] [debug]" in stderr_run.stderr, stderr_run.stderr
    assert not any(p.is_file() for p in mint_home.rglob("*"))

    # Error runs flush [error] entries to SPDLOG_FILE without leaking secrets.
    # 失败运行时将 [error] 刷入 SPDLOG_FILE 且不泄露密钥。
    missing_key_log = root / "err-logs" / "missing-key.log"
    missing_key = run(secret_prompt, key=None, extra_env={"SPDLOG_FILE": str(missing_key_log)})
    assert missing_key.returncode != 0
    missing_text = missing_key_log.read_text(encoding="utf-8")
    assert "[error]" in missing_text and "status=failed" in missing_text, missing_text
    assert secret_prompt not in missing_text

    bad_flag_log = root / "err-logs" / "bad-flag.log"
    bad_flag = run("--unknown-flag", key=None, extra_env={"SPDLOG_FILE": str(bad_flag_log)})
    assert bad_flag.returncode != 0
    bad_flag_text = bad_flag_log.read_text(encoding="utf-8")
    assert "[error]" in bad_flag_text and "[cli] failed" in bad_flag_text, bad_flag_text

    server_err_log = root / "err-logs" / "server-500.log"
    server_err = run(secret_prompt, replies=[(500, {"error": {"message": f"boom {KEY}"}})],
                     extra_env={"SPDLOG_FILE": str(server_err_log)})
    assert server_err.returncode != 0
    server_err_text = server_err_log.read_text(encoding="utf-8")
    assert "[error]" in server_err_text and "status=failed" in server_err_text, server_err_text
    assert KEY not in server_err_text and secret_prompt not in server_err_text


if __name__ == "__main__":
    run_scripted(test_logging_cli)
