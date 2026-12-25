#pragma once

#include "inference/model_options.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace mint {

enum class CliAction { Run, Help, Version, Instructions, Sessions, TaskStatus, Skills, Agents, Checks, Models, ListModels, SyncModels, Doctor, DoctorNetwork, Review, ReviewPreview, Serve };
enum class PermissionMode { Ask, AutoEdit, Rules, Yolo };

struct CliOptions {
    CliAction action = CliAction::Run;
    ModelOptions models;
    bool editing = false;
    bool delegate_edit = false;
    bool plan_only = false;
    bool continue_task = false;
    bool durable = false;
    bool shell = false;
    std::optional<std::string> permission_mode;
    std::optional<std::string> verify;
    std::optional<std::string> sandbox;
    std::optional<std::string> output_schema;
    std::optional<std::string> mcp_server;
    std::optional<std::string> mcp_url;
    std::vector<std::string> mcp_tools;
    std::vector<std::string> attachments;
    std::vector<std::string> skills;
    std::optional<std::string> agent;
    std::optional<std::string> lsp_server;
    std::map<std::string, std::string> hooks;
    std::optional<std::string> cwd;
    std::optional<std::string> worktree;
    bool web = false;
    bool trust_project = false;
    bool trace = false;
    bool json = false;
    bool stream = false;
    std::optional<std::string> reasoning_effort;
    bool show_thinking = false;
    std::optional<std::string> review_base;
    bool semantic_summary = false;
    bool summary_set = false;
    bool project_instructions = true;
    std::optional<std::string> scope;
    bool tui = false;
    bool no_history = false;
    bool resume_latest = false;
    bool auto_session = false;
    bool resume = false;
    std::string session;
    // An absent question selects stdin or chat. An explicitly empty prompt is invalid.
    // 未提供问题时从标准输入读取或进入对话，显式传入的空问题无效。
    std::optional<std::string> question;

    PermissionMode approval_mode() const;
    bool needs_approval_prompt() const;
    bool has_external_tools() const { return mcp_server || mcp_url || lsp_server || !hooks.empty(); }
};

#ifdef _WIN32
using CliChar = wchar_t;
#else
using CliChar = char;
#endif

std::string cli_help();
std::string format_checks(const std::vector<std::string>& commands);
CliOptions parse_cli_options(int argc, const CliChar* const argv[]);

} // namespace mint（命名空间结束）
