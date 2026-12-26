#include "settings/env_config.h"
#include "settings/runtime_config.h"
#include "settings/settings.h"
#include "providers/user_config.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <filesystem>
#include <source_location>
#include <string_view>
#include <vector>

namespace {

using namespace mint;
using mint::test::check;

void rejected(std::string_view text, std::source_location where = std::source_location::current()) {
    mint::test::expect_error([&] { static_cast<void>(parse_user_config(text)); }, where);
}

} // namespace（匿名命名空间）

int main() {
    const auto cfg = parse_user_config(R"({
        "provider": "openai-chat",
        "model": "qwen2.5-coder",
        "base_url": "http://127.0.0.1:11434/v1",
        "price_per_mtok": "0,0,0",
        "subagent_provider": "anthropic",
        "subagent_model": "claude-haiku-5-5",
        "summary_mode": "semantic",
        "sandbox": "workspace-write",
        "web": {"mode": "auto", "max_searches": 2},
        "max_steps": 12,
        "max_calls": 24,
        "max_parallel_reads": 6,
        "max_output_tokens": 2048,
        "turn_input_tokens": 50000,
        "turn_output_tokens": 4096,
        "turn_usd": "0.25",
        "summary_usd": "0",
        "run_usd": "2.5",
        "max_retries": 3
    })");
    check(cfg.loaded && cfg.provider == "openai-chat" && cfg.model == "qwen2.5-coder", "bad provider/model");
    check(cfg.base_url == "http://127.0.0.1:11434/v1" && cfg.price_per_mtok == "0,0,0", "bad base/price");
    check(cfg.subagent_provider == "anthropic" && cfg.subagent_model == "claude-haiku-5-5", "bad subagent");
    check(cfg.summary_mode == "semantic" && cfg.sandbox == "workspace-write", "bad mode/sandbox");
    check(cfg.web_mode == "auto" && cfg.max_web_searches == 2);
    check(!parse_user_config("{}").web_mode);
    const auto enrolled = mint::change_model_preference("{}", "keychain", "google", "");
    check(parse_user_config(enrolled).keychain_providers == std::vector<std::string>{"google"});
    rejected(R"({"keychain_providers":["openai-chat"]})");
    rejected(R"({"keychain_providers":["ollama"]})");
    rejected(R"({"keychain_providers":"google"})");
    rejected(R"({"provider":"google","provider":"openai"})");
    mint::test::expect_error([] {
        static_cast<void>(mint::change_model_preference(R"({"base_url":"https://gateway.invalid/v1"})",
                                                       "default", "google", "gemini-test"));
    });
    check(!parse_user_config(R"({"web":{"mode":"ask"}})").max_web_searches);
    const auto search_only = parse_user_config(R"({"web":{"max_searches":1}})");
    check(!search_only.web_mode && search_only.max_web_searches == 1);
    check(parse_user_config(R"({"web":{"max_searches":0}})").max_web_searches == 0);
    check(parse_user_config(R"({"web":{"max_searches":8,"mode":"ask"}})").max_web_searches == 8);
    check(parse_user_config(R"({"web":{"mode":"ask"}})").web_mode == "ask");
    check(parse_user_config(R"({"web":{"mode":"off"}})").web_mode == "off");
    check(cfg.max_steps == 12 && cfg.max_calls == 24 && cfg.max_parallel_reads == 6, "bad counts");
    check(cfg.max_output_tokens == 2048 && cfg.turn_input_tokens == 50000 && cfg.turn_output_tokens == 4096, "bad tokens");
    check(cfg.turn_usd == "0.25" && cfg.summary_usd == "0" && cfg.run_usd == "2.5", "bad usd");
    check(cfg.max_retries == 3, "bad max_retries");
    check(parse_user_config(R"({"max_retries":0})").max_retries == 0, "max_retries 0 rejected");
    check(parse_user_config(R"({"max_retries":5})").max_retries == 5, "max_retries 5 rejected");
    check(parse_user_config(R"({"max_subagents":4,"reasoning_effort":"high"})").max_subagents == 4, "max_subagents rejected");
    check(parse_user_config(R"({"reasoning_effort":"low"})").reasoning_effort == "low", "reasoning_effort rejected");
    check(parse_user_config(R"({"reasoning_effort":"xhigh"})").reasoning_effort == "xhigh", "xhigh rejected");

    // Reject privileged keys, credentials, ambiguous web modes and out-of-range values.
    // 拒绝提权字段、凭据、含义不清的联网模式及越界数值。
    for (const auto* bad : {
             R"([])",
             R"({broken)",
             R"({"nested":{}})",
             R"({"edit":true})",
             R"({"shell":true})",
             R"({"api_key":"sk-secret"})",
             R"({"openai_api_key":"sk-secret"})",
             R"({"anthropic_api_key":"sk-secret"})",
             R"({"gemini_api_key":"sk-secret"})",
             R"({"mint_chat_api_key":"sk-secret"})",
             R"({"max_retries":6})",
             R"({"unknown_field":"x"})",
             R"({"summary_mode":"auto"})",
             R"({"sandbox":"yolo"})",
             R"({"web_mode":"auto"})",
             R"({"web":"ask"})",
             R"({"web":true})",
             R"({"web":null})",
             R"({"web":[]})",
             R"({"web":{}})",
             R"({"web":{"enabled":true}})",
             R"({"web":{"mode":"on"}})",
             R"({"web":{"mode":"always"}})",
             R"({"web":{"mode":"AUTO"}})",
             R"({"web":{"mode":false}})",
             R"({"web":{"mode":null}})",
             R"({"web":{"mode":{"value":"auto"}}})",
             R"({"web":{"mode":"auto","allow":["example.org"]}})",
             R"({"web":{"mode":"ask","api_key":"secret"}})",
             R"({"web":{"mode":"off","mode":"auto"}})",
             R"({"max_web_searches":1})",
             R"({"web":{"max_searches":-1}})",
             R"({"web":{"max_searches":9}})",
             R"({"web":{"max_searches":1.0}})",
             R"({"web":{"max_searches":"1"}})",
             R"({"web":{"max_searches":true}})",
             R"({"web":{"max_searches":null}})",
             R"({"web":{"max_searches":1,"mode":"on"}})",
             R"({"web":{"max_searches":1,"mode":"ask","extra":false}})",
             R"({"web":{"max_searches":0,"mode":"auto","max_searches":1}})",
             R"({"web":{"mode":"off"},"max_steps":8,"web":{"mode":"auto"}})",
             R"({"max_steps":0})",
             R"({"max_steps":65})",
             R"({"max_calls":257})",
             R"({"max_parallel_reads":9})",
             R"({"max_subagents":0})",
             R"({"max_subagents":9})",
             R"({"reasoning_effort":"ultra"})",
             R"({"max_output_tokens":15})",
             R"({"turn_usd":"0"})",
             R"({"price_per_mtok":"bad"})",
         }) {
        rejected(bad);
    }

    // Structured settings.json parsing, trust gating, and command rule matching.
    // 结构化 settings.json 解析、信任隔离与命令权限规则匹配。
    const auto parsed = parse_settings(R"({
        "skills": ["review"],
        "permissions": {"allow_commands": ["git status"], "deny_commands": ["rm -rf"]},
        "mcp_servers": {"docs": {"command": ["python3", "srv.py"], "allowed_tools": ["lookup"], "timeout_seconds": 10}},
        "lsp_servers": {"cpp": {"command": ["clangd"], "extensions": [".CPP", ".h"]}},
        "hooks": {"post_tool": "echo ok", "stop": "echo stop"}
    })", true);
    check(parsed.skills == std::vector<std::string>({"review"}), "bad skills");
    check(parsed.mcp_servers.size() == 1 && parsed.mcp_servers[0].name == "docs" &&
          parsed.mcp_servers[0].timeout_seconds == 10, "bad mcp server");
    check(parsed.lsp_servers.size() == 1 && parsed.lsp_servers[0].extensions[0] == ".cpp", "bad lsp ext");
    check(parsed.hooks.at("post_tool") == "echo ok", "bad hook");
    check(parsed.hooks.at("stop") == "echo stop", "bad stop hook");
    mint::test::expect_error([] {
        static_cast<void>(parse_settings(R"({"hooks":{"unknown_event":"echo nope"}})", true));
    });

    const auto untrusted = parse_settings(R"({
        "skills": ["proj"],
        "permissions": {"allow_commands": ["npm test"], "deny_commands": ["curl"]},
        "hooks": {"pre_tool": "evil"}
    })", false);
    check(untrusted.project_skipped_privileged && untrusted.skills == std::vector<std::string>({"proj"}) &&
          untrusted.permissions.deny_commands == std::vector<std::string>({"curl"}) &&
          untrusted.permissions.allow_commands.empty() && untrusted.hooks.empty(),
          "untrusted project settings leaked privileged keys");

    check(command_matches_rule("git status --short", "git status"), "prefix rule failed");
    check(command_matches_rule("  git status", "git status"), "leading space match failed");
    check(!command_matches_rule("git status2", "git status"), "word boundary failed");
    check(command_allowed_by_rule("git status --short", "git status"));
    check(!command_allowed_by_rule("git status && echo next", "git status"));
    check(command_allowed_by_rule("git status && echo next", "git status && echo next"));
    check(!command_allowed_by_rule("   ", " "));
    check(command_matches_rule("rm -rf /", "rm -rf"), "deny prefix failed");

    mint::test::TempDir dir("settings");
    const auto home = dir.path / "home";
    const auto proj = dir.path / "proj";
    std::filesystem::create_directories(home);
    std::filesystem::create_directories(proj / ".mint");
    mint::test::write_file(home / "settings.json", R"({"permissions":{"allow_commands":["git status"]}})");
    mint::test::write_file(proj / ".mint" / "settings.json", R"({
        "skills": ["proj-skill"],
        "permissions": {"allow_commands": ["ctest"], "deny_commands": ["sudo"]},
        "hooks": {"post_tool": "true"}
    })");
    const mint::test::EnvVar home_env("MINT_HOME", home);
    mint::test::write_file(home / "config.json", R"({"web":{"mode":"off","max_searches":0}})");
    const auto loaded = load_user_config();
    check(loaded.web_mode == "off" && loaded.max_web_searches == 0);
    const auto safe = load_settings(proj, false);
    check(safe.user_loaded && safe.project_loaded && safe.project_skipped_privileged, "flags mismatch");
    check(safe.permissions.allow_commands == std::vector<std::string>({"git status"}), "untrusted allow leaked");
    check(safe.permissions.deny_commands == std::vector<std::string>({"sudo"}), "deny missing");
    check(safe.hooks.empty(), "untrusted hook leaked");
    const auto trusted = load_settings(proj, true);
    check(trusted.user_allow_rules == 1 && trusted.user_deny_rules == 0, "wrong permission provenance");
    const auto files = parse_settings(R"({"permissions":{"allow_edits":["src/main.cpp"],"deny_edits":["a.cpp"]}})", false);
    check(files.project_skipped_privileged && files.permissions.allow_edits.empty() &&
          files.permissions.deny_edits == std::vector<std::string>{"a.cpp"}, "untrusted file approval");
    const auto config_files = parse_settings(
        R"({"permissions":{"allow_edits":[".gitignore","src/*","docs/**/*.md","src/*.{h,cpp}","lib/foo?.c"],"deny_edits":[".github/workflows/ci.yml","**/*.secret"]}})", true);
    check(config_files.permissions.allow_edits ==
              std::vector<std::string>{".gitignore", "src/*", "docs/**/*.md", "src/*.{h,cpp}", "lib/foo?.c"} &&
          config_files.permissions.deny_edits ==
              std::vector<std::string>{".github/workflows/ci.yml", "**/*.secret"});
    for (const auto* name : {"../main.cpp", ".hidden", "src/./main.cpp", "src//x", "/tmp/main",
                             ".gitignore/child", ".github/.env", ".github/../file", ".mint/settings.json",
                             "src\\*.cpp", "/**.cpp", "src/../**/*.cpp", "{.env,src}/*.h", ".git/*", ".env.*"}) {
        mint::test::expect_error([&] {
            static_cast<void>(parse_settings(std::string(R"({"permissions":{"allow_edits":[")") + name + R"("]}})"));
        });
    }
    check(!trusted.project_skipped_privileged && trusted.permissions.allow_commands.size() == 2 &&
          trusted.hooks.contains("post_tool"), "trusted load failed");
    mint::test::expect_error([] { static_cast<void>(parse_settings(R"({"unknown":1})")); });
    mint::test::expect_error([] { static_cast<void>(parse_settings(R"({"lsp_servers":{"a":{"command":["x"],"extensions":["cpp"]}}})")); });

    const auto http_mcp = parse_settings(R"({
        "mcp_servers": {
            "remote": {"url": "https://example.com/mcp", "allowed_tools": ["search"], "timeout_seconds": 8}
        }
    })", true);
    check(http_mcp.mcp_servers.size() == 1 && http_mcp.mcp_servers[0].url == "https://example.com/mcp" &&
          http_mcp.mcp_servers[0].command.empty() && http_mcp.mcp_servers[0].timeout_seconds == 8,
          "HTTP MCP settings parse failed");
    const auto untrusted_http = parse_settings(R"({
        "mcp_servers": {"remote": {"url": "https://example.com/mcp", "allowed_tools": ["search"]}}
    })", false);
    check(untrusted_http.project_skipped_privileged && untrusted_http.mcp_servers.empty(),
          "Untrusted HTTP MCP server leaked");
    mint::test::expect_error([] {
        static_cast<void>(parse_settings(R"({"mcp_servers":{"both":{"command":["x"],"url":"https://a/mcp","allowed_tools":["t"]}}})"));
    });
    mint::test::expect_error([] {
        static_cast<void>(parse_settings(R"({"mcp_servers":{"none":{"allowed_tools":["t"]}}})"));
    });

    // MCP HTTP custom headers and bearer_token_env validation.
    // MCP HTTP 自定义请求头与 bearer_token_env 校验。
    const auto auth_mcp = parse_settings(R"({
        "mcp_servers": {
            "authed": {
                "url": "https://example.com/mcp",
                "headers": {"X-Mint-Test": "wave7"},
                "bearer_token_env": "MY_MCP_TOKEN",
                "allowed_tools": ["search"]
            }
        }
    })", true);
    check(auth_mcp.mcp_servers.size() == 1 &&
          auth_mcp.mcp_servers[0].headers.at("X-Mint-Test") == "wave7" &&
          auth_mcp.mcp_servers[0].bearer_token_env == "MY_MCP_TOKEN",
          "MCP HTTP headers/bearer_token_env parse failed");
    const auto untrusted_auth = parse_settings(R"({
        "mcp_servers": {
            "authed": {
                "url": "https://example.com/mcp",
                "headers": {"X-Mint-Test": "wave7"},
                "bearer_token_env": "MY_MCP_TOKEN",
                "allowed_tools": ["search"]
            }
        }
    })", false);
    check(untrusted_auth.project_skipped_privileged && untrusted_auth.mcp_servers.empty(),
          "Untrusted authed MCP server leaked");
    const auto wildcard_mcp = parse_settings(R"({
        "mcp_servers": {
            "alltools": {"url": "https://example.com/mcp", "allowed_tools": ["*"]}
        }
    })", true);
    check(wildcard_mcp.mcp_servers.size() == 1 &&
          wildcard_mcp.mcp_servers[0].allowed_tools == std::vector<std::string>{"*"},
          "Wildcard allowed_tools failed");
    for (const auto* bad_mcp : {
             R"({"mcp_servers":{"a":{"url":"https://e/mcp","headers":{"Authorization":"Bearer x"},"allowed_tools":["t"]}}})",
             R"({"mcp_servers":{"a":{"url":"https://e/mcp","headers":{"Content-Type":"text/plain"},"allowed_tools":["t"]}}})",
             R"({"mcp_servers":{"a":{"url":"https://e/mcp","headers":{"Mcp-Session-Id":"s"},"allowed_tools":["t"]}}})",
             R"({"mcp_servers":{"a":{"url":"https://e/mcp","bearer_token_env":"1BAD","allowed_tools":["t"]}}})",
             R"({"mcp_servers":{"a":{"command":["x"],"headers":{"X-A":"1"},"allowed_tools":["t"]}}})",
             R"({"mcp_servers":{"a":{"command":["x"],"bearer_token_env":"TOKEN","allowed_tools":["t"]}}})",
             R"({"mcp_servers":{"a":{"url":"https://e/mcp","allowed_tools":["*","lookup"]}}})",
         }) {
        mint::test::expect_error([&] { static_cast<void>(parse_settings(bad_mcp, true)); });
    }

    // JSONC comments and trailing commas work in config.json and settings.json while preserving URLs and rejecting bad syntax.
    // config.json 与 settings.json 支持 JSONC 注释与尾逗号，同时保留字符串中的 URL 并继续拒绝非法语法。
    const auto jsonc_cfg = parse_user_config(R"({
        // Line comment with trailing comma and URL literal
        "provider": "openai-chat",
        "base_url": "https://example.com/v1", /* inline block comment */
        "web": {
            "mode": "ask", // comment inside nested object
        },
        /* multi-line
           block comment */
        "max_steps": 10,
    })");
    check(jsonc_cfg.provider == "openai-chat" && jsonc_cfg.base_url == "https://example.com/v1" &&
          jsonc_cfg.web_mode == "ask" && jsonc_cfg.max_steps == 10,
          "JSONC user config parse failed");
    const auto jsonc_settings = parse_settings(R"({
        // Project settings with comments and trailing commas
        "skills": ["review",],
        "permissions": {
            "allow_commands": ["git status", /* trailing */],
        },
    })", true);
    check(jsonc_settings.skills == std::vector<std::string>{"review"} &&
          jsonc_settings.permissions.allow_commands == std::vector<std::string>{"git status"},
          "JSONC settings parse failed");
    rejected(R"({"provider": "openai" /* unterminated)");
    rejected(R"({"favorite_models": [,]})");
    rejected(R"({"favorite_models": ["openai:a",,]})");
    // Comments are whitespace, never a way to concatenate two tokens.
    // 注释相当于空白，不能把两个独立的词法单元拼接起来。
    rejected(R"({"max_steps": 1/**/2})");
    mint::test::expect_error([] {
        parse_settings(R"({"mcp_servers":{"demo":{"command":["demo"],"allowed_tools":["x"],"timeout_seconds":1/*x*/0}}})", true);
    });

    // Compound shell deny rules catch chained segments and command substitutions; compound allow rules
    // allow safe chains where every segment matches while rejecting pipes, redirections, and substitutions.
    // 复合 Shell 拒绝规则可拦截串联分段与命令替换；放行规则仅放行各段均安全命中的串联命令，拒绝管道、重定向与命令替换。
    check(command_matches_rule("echo hi && rm -rf /", "rm -rf"), "Compound && deny bypass");
    check(command_matches_rule("echo hi; rm -rf /", "rm -rf"), "Compound ; deny bypass");
    check(command_matches_rule("echo hi | rm -rf /", "rm -rf"), "Compound | deny bypass");
    check(command_matches_rule("echo $(rm -rf /)", "rm -rf"), "Subshell $() deny bypass");
    check(command_matches_rule("echo \"$(rm -rf /)\"", "rm -rf"), "Double-quoted $() deny bypass");
    check(command_matches_rule("echo `rm -rf /`", "rm -rf"), "Backtick deny bypass");
    check(!command_matches_rule("echo 'rm -rf /'", "rm -rf"), "Single-quoted literal false positive");
    check(!command_matches_rule("git status && ctest -q", "rm -rf"), "Safe compound falsely matched deny");
    check(command_matches_rule("echo ok && (blocked arg) > log", "blocked"));
    check(command_matches_rule("printf test; blocked>log", "blocked"));
    check(command_matches_rule("echo item\\; blocked", "blocked", CommandSyntax::PowerShell));
    check(!command_matches_rule("echo item\\; blocked", "blocked", CommandSyntax::Posix));
    check(command_matches_rule("echo value`n; blocked", "blocked", CommandSyntax::PowerShell));
    check(command_matches_rule("echo $(echo $(echo $(echo $(echo $(echo $(echo $(echo $(blocked)))))))))", "blocked"));
    check(!command_matches_rule("echo \"safe ; blocked\"", "blocked"));

    const std::vector<std::string> allows{"git status", "ctest"};
    check(command_allowed_by_rules("git status && ctest -q", allows), "Safe && compound rejected");
    check(command_allowed_by_rules("git status ; ctest --output-on-failure", allows), "Safe ; compound rejected");
    check(command_allowed_by_rules("git status\nctest -q", allows), "Safe newline compound rejected");
    check(!command_allowed_by_rules("git status && ctest -q", allows, true), "Exact-only rules mode accepted compound");
    check(!command_allowed_by_rules("git status && curl https://example.com", allows), "Unallowed second segment accepted");
    check(!command_allowed_by_rules("git status > out.txt", allows), "Redirection accepted");
    check(!command_allowed_by_rules("git status | cat", allows), "Pipe accepted");
    check(!command_allowed_by_rules("git status & ctest", allows), "Background & accepted");
    check(!command_allowed_by_rules("git status && $(ctest)", allows), "Command substitution accepted");

    // deny_edits permits defense-in-depth dotfile/sensitive rules while still blocking traversal/absolute paths.
    // deny_edits 允许显式屏蔽敏感文件与隐藏目录，但仍拒绝父目录跳转与绝对路径。
    const auto deny_sensitive = parse_settings(
        R"({"permissions":{"deny_edits":[".env",".env.*",".mint/**",".git/**"]}})", false);
    check(deny_sensitive.permissions.deny_edits.size() == 4);
    const auto deny_matcher = compile_edit_rules_matcher(deny_sensitive.permissions.deny_edits);
    check(deny_matcher(".env", false) && deny_matcher(".env.local", false) &&
          deny_matcher(".mint/settings.json", false) && deny_matcher(".git/config", false));
    for (const auto* bad_deny : {"../secret", "/etc/passwd", "src/../.env"}) {
        mint::test::expect_error([&] {
            static_cast<void>(parse_settings(std::string(R"({"permissions":{"deny_edits":[")") + bad_deny + R"("]}})", false));
        });
    }

    // Hardened deny-rule normalization blocks env/wrapper/quote/path bypasses without relaxing allow rules.
    // 加固后的拒绝规则归一化可拦截环境变量、包装命令、引号与绝对路径绕过，同时不放宽放行规则。
    for (const auto* bypass : {
             "FOO=1 rm -rf /",
             "/bin/rm -rf /",
             "'rm' -rf /",
             "\"rm\" -rf /",
             "\\rm -rf /",
             "env rm -rf /",
             "env -i FOO=1 /bin/rm -rf /",
             "command rm -rf /",
             "exec rm -rf /",
         }) {
        check(command_matches_rule(bypass, "rm -rf"), std::string("Deny bypass not caught: ") + bypass);
    }
    check(!command_allowed_by_rule("FOO=1 git status", "git status"));
    check(!command_allowed_by_rule("/usr/bin/git status", "git status"));

    // Verify unified RuntimeConfig resolution precedence, provenance, merging, and formatting.
    // 验证统一 RuntimeConfig 的优先级解析、来源标记、配置合并与格式化输出。
    {
        const mint::test::EnvVar env_sandbox("MINT_SHELL_SANDBOX");
        const mint::test::EnvVar env_steps("MINT_MAX_STEPS");
        const mint::test::EnvVar env_calls("MINT_MAX_CALLS");
        const mint::test::EnvVar env_reads("MINT_MAX_PARALLEL_READS");
        const mint::test::EnvVar env_subs("MINT_MAX_SUBAGENTS");
        const mint::test::EnvVar env_searches("MINT_MAX_WEB_SEARCHES");
        const mint::test::EnvVar env_token("MINT_TEST_MCP_TOKEN");

        UserConfig user = parse_user_config(R"({
            "sandbox": "workspace-write",
            "web": {"mode": "ask", "max_searches": 3},
            "max_steps": 12,
            "max_calls": 20,
            "max_parallel_reads": 6,
            "max_subagents": 4,
            "summary_mode": "semantic"
        })");
        Settings settings = parse_settings(R"({
            "skills": ["s1", "s2"],
            "hooks": {"pre_turn": "echo base", "post_tool": "echo post"}
        })", true);
        settings.user_loaded = true;
        settings.project_loaded = true;

        RuntimeConfigInputs inputs;
        inputs.shell_supported = true;
        inputs.web_fetch_available = true;
        inputs.delegation = true;
        inputs.verify_enabled = true;
        inputs.trust_project = true;
        inputs.cli_skills = {"s2", "s3"};
        inputs.cli_hooks = {{"pre_turn", "echo override"}};

        const auto from_config = resolve_runtime_config(inputs, user, settings);
        check(from_config.sandbox.value == "workspace-write" && from_config.sandbox.source == "config.json");
        check(from_config.web_mode.value == "ask" && from_config.web_mode.source == "config.json");
        check(from_config.max_web_searches == 3);
        check(from_config.max_steps.value == 12 && from_config.max_steps.source == "config.json");
        check(from_config.max_calls.value == 20 && from_config.max_calls.source == "config.json");
        check(from_config.max_parallel_reads.value == 6 && from_config.max_parallel_reads.source == "config.json");
        check(from_config.max_subagents.value == 4 && from_config.max_subagents.source == "config.json");
        check(from_config.semantic_summary);
        check(from_config.skills == std::vector<std::string>({"s1", "s2", "s3"}));
        check(from_config.hooks.at("pre_turn") == "echo override" && from_config.hooks.at("post_tool") == "echo post");

        const auto formatted = format_configuration(from_config);
        check(formatted.find("User config.json  loaded\n") != std::string::npos);
        check(formatted.find("Project settings.json  loaded  (trusted)\n") != std::string::npos);
        check(formatted.find("Max steps  12  (config.json)\n") != std::string::npos);
        check(formatted.find("Max subagents  4  (config.json)\n") != std::string::npos);
        check(formatted.find("Verification  enabled\n") != std::string::npos);

        // ENV overrides config.json, CLI overrides ENV.
        // 环境变量覆盖 config.json，命令行参数覆盖环境变量。
        {
            const mint::test::EnvVar set_sandbox("MINT_SHELL_SANDBOX", "read-only");
            const mint::test::EnvVar set_steps("MINT_MAX_STEPS", "18");
            const mint::test::EnvVar set_calls("MINT_MAX_CALLS", "40");
            const auto from_env = resolve_runtime_config(inputs, user, settings);
            check(from_env.sandbox.value == "read-only" && from_env.sandbox.source == "MINT_SHELL_SANDBOX");
            check(from_env.max_steps.value == 18 && from_env.max_steps.source == "MINT_MAX_STEPS");
            check(from_env.max_calls.value == 40 && from_env.max_calls.source == "MINT_MAX_CALLS");

            RuntimeConfigInputs cli_override = inputs;
            cli_override.sandbox = "off";
            cli_override.web = true;
            cli_override.delegation = false;
            cli_override.plan_only = true;
            const auto from_cli = resolve_runtime_config(cli_override, user, settings);
            check(from_cli.sandbox.value == "off" && from_cli.sandbox.source == "--sandbox");
            check(from_cli.web_mode.value == "on" && from_cli.web_mode.source == "--web");
            check(from_cli.hooks.size() == 1 && from_cli.hooks.at("pre_turn") == "echo override");
            check(format_configuration(from_cli).find("Max subagents") == std::string::npos);
        }

        // delegate_edit elevates default steps/calls to 16/32 when unset in config and env.
        // 当配置与环境变量均未指定时，delegate_edit 将默认步数/调用数提升为 16/32。
        RuntimeConfigInputs worker_inputs;
        worker_inputs.shell_supported = false;
        worker_inputs.delegate_edit = true;
        const auto worker_cfg = resolve_runtime_config(worker_inputs, UserConfig{}, Settings{});
        check(worker_cfg.sandbox.value == "unavailable" && worker_cfg.sandbox.source == "build");
        check(worker_cfg.max_steps.value == 16 && worker_cfg.max_steps.source == "default");
        check(worker_cfg.max_calls.value == 32 && worker_cfg.max_calls.source == "default");

        // Invalid sandbox env rejects when shell is supported.
        // 支持 Shell 时非法 MINT_SHELL_SANDBOX 值应被拒绝。
        {
            const mint::test::EnvVar bad_sandbox("MINT_SHELL_SANDBOX", "bogus");
            mint::test::expect_error([&] { static_cast<void>(resolve_runtime_config(inputs, user, settings)); });
        }

        // Merging more than 4 unique skills is rejected.
        // 合并后超过 4 个不重复技能时应报错。
        RuntimeConfigInputs too_many_skills = inputs;
        too_many_skills.cli_skills = {"s3", "s4", "s5"};
        mint::test::expect_error([&] { static_cast<void>(resolve_runtime_config(too_many_skills, user, settings)); });

        // read_mcp_bearer_token rejects missing or control-character tokens and returns valid ones.
        // read_mcp_bearer_token 拒绝缺失或含换行符的令牌，并返回合法值。
        mint::test::expect_error([&] { static_cast<void>(read_mcp_bearer_token("docs", "MINT_TEST_MCP_TOKEN")); });
        {
            const mint::test::EnvVar good_tok("MINT_TEST_MCP_TOKEN", "tok-123");
            check(read_mcp_bearer_token("docs", "MINT_TEST_MCP_TOKEN") == "tok-123");
        }
        {
            const mint::test::EnvVar bad_tok("MINT_TEST_MCP_TOKEN", "bad\ntok");
            mint::test::expect_error([&] { static_cast<void>(read_mcp_bearer_token("docs", "MINT_TEST_MCP_TOKEN")); });
        }
    }
}
