"""Verify offline --skills discovery, precedence, --skill injection, and preflight rejection.
验证离线 --skills 发现、项目优先覆盖、--skill 指令注入以及启动前校验拦截。
"""

from functools import partial

from support.cli import responses_env, run_cli
from support.loopback import run_scripted
from support.responses import answer


def test_skills_cli(mint, root, server):
    home = root / "mint-home"
    env = responses_env(root, server, MINT_HOME=str(home))
    run = partial(run_cli, mint, root, server, env=env, timeout=15)

    # Offline discovery creates no state directories and makes no provider requests.
    # 离线发现不创建状态目录，也不发送任何模型请求。
    empty = run("--skills")
    assert empty.returncode == 0 and "No skills discovered." in empty.stdout, empty
    assert not home.exists() and not server.calls

    proj = root / ".mint" / "skills" / "review-style"
    proj.mkdir(parents=True)
    (proj / "SKILL.md").write_text("---\ndescription: Project review rules\n---\nPROJECT_SKILL_MARKER\n", encoding="utf-8")
    user_dup = home / "skills" / "review-style"
    user_dup.mkdir(parents=True)
    (user_dup / "SKILL.md").write_text("---\ndescription: User duplicate\n---\nUSER_DUP_MARKER\n", encoding="utf-8")
    user_only = home / "skills" / "extra"
    user_only.mkdir(parents=True)
    (user_only / "SKILL.md").write_text("---\ndescription: User extra\n---\nUSER_EXTRA_MARKER\n", encoding="utf-8")

    listed = run("--skills")
    assert listed.returncode == 0 and not server.calls
    assert "review-style" in listed.stdout and "[project]" in listed.stdout
    assert "extra" in listed.stdout and "[user]" in listed.stdout

    ok = run("--skill", "review-style", "--skill", "extra", "check", replies=[answer("done")])
    assert ok.returncode == 0 and ok.stdout == "done\n", ok
    req = server.calls[0][2]
    assert "PROJECT_SKILL_MARKER" in req["instructions"]
    assert "USER_EXTRA_MARKER" in req["instructions"]
    assert "USER_DUP_MARKER" not in req["instructions"]
    assert {t["name"] for t in req["tools"]} == {"list_files", "find_files", "read_file", "search", "update_plan"}

    missing = run("--skill", "does-not-exist", "check")
    assert missing.returncode != 0 and not server.calls, missing

    # Verify .agents/skills and .claude/skills discovery, .mint precedence, and --cwd.
    # 验证 .agents/skills 与 .claude/skills 发现、.mint 优先级覆盖以及 --cwd。
    other = root / "other-ws"
    (other / ".mint" / "skills" / "shared").mkdir(parents=True)
    (other / ".mint" / "skills" / "shared" / "SKILL.md").write_text("MINT_WINS\n", encoding="utf-8")
    (other / ".agents" / "skills" / "shared").mkdir(parents=True)
    (other / ".agents" / "skills" / "shared" / "SKILL.md").write_text("AGENTS_LOSES\n", encoding="utf-8")
    (other / ".agents" / "skills" / "agent-only").mkdir(parents=True)
    (other / ".agents" / "skills" / "agent-only" / "SKILL.md").write_text("AGENT_SKILL\n", encoding="utf-8")
    (other / ".claude" / "skills" / "claude-only").mkdir(parents=True)
    (other / ".claude" / "skills" / "claude-only" / "SKILL.md").write_text("CLAUDE_SKILL\n", encoding="utf-8")
    cwd_list = run("--cwd", str(other), "--skills")
    assert cwd_list.returncode == 0 and not server.calls, cwd_list
    assert "shared" in cwd_list.stdout and "agent-only" in cwd_list.stdout and "claude-only" in cwd_list.stdout
    cwd_run = run("--cwd", str(other), "--skill", "shared", "--skill", "agent-only", "--skill", "claude-only",
                  "check", replies=[answer("ok")])
    assert cwd_run.returncode == 0, cwd_run
    inst = server.calls[0][2]["instructions"]
    assert "MINT_WINS" in inst and "AGENTS_LOSES" not in inst
    assert "AGENT_SKILL" in inst and "CLAUDE_SKILL" in inst


if __name__ == "__main__":
    run_scripted(test_skills_cli)
