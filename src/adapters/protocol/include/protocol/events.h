#pragma once

#include "core/agent_profile.h"
#include "core/tool.h"
#include "runtime/result.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

std::string format_tool_arguments_json(const ToolArguments& args, std::size_t max_bytes = 4096);
std::string format_hook_payload(std::string_view event, std::string_view model,
                                std::string_view session, std::string_view detail,
                                std::string_view arguments_json = {});
HookDecision parse_hook_output(std::string_view output, int exit_code, bool timed_out, int signal);
std::string format_jsonrpc_result(std::string_view id, std::string_view inner_json, bool numeric_id = false);
std::string format_jsonrpc_error(std::string_view id, int code, std::string_view message, bool numeric_id = false);
std::string format_json_event(const RuntimeEvent& event, std::string_view request_id = {});
std::string format_json_delta(std::string_view text, std::string_view request_id = {});
std::string format_json_thinking_delta(std::string_view text, std::string_view request_id = {});
std::string format_json_result(const TurnResult& result, const std::optional<TurnUsage>& last_usage,
                               const RunUsage& run_usage, std::string_view model,
                               std::string_view request_id = {}, bool jsonrpc = false,
                               bool numeric_id = false);
std::string format_json_error(std::string_view message, std::string_view request_id = {});
std::string format_task_status(std::string_view session, std::uint64_t revision, const PausedTask* task);
// No paths, command text, credentials or server addresses enter the handshake.
// 握手消息不包含路径、命令文本、凭据或服务地址。
struct PermissionSnapshot {
    std::string mode = "ask";
    std::string edit = "off";
    std::string shell = "off";
    std::string sandbox = "off";
    std::string web = "off";
    bool search = false;
    bool plan_only = false;
    std::size_t files = 0;
    std::size_t commands = 0;
    std::size_t jobs = 0;
};

std::string format_json_ready(std::string_view model, std::string_view session, std::size_t exchanges,
                              const PermissionSnapshot& permissions = {});
std::string format_json_initialized(std::string_view request_id, const PermissionSnapshot& permissions);

struct ServerActivity {
    bool busy;
    std::string_view active_request_id;
    std::size_t queued;
    bool cancelling;
    std::string_view pending_approval_id = {};
};

std::string format_json_status(std::string_view model, std::string_view session, std::size_t exchanges,
                               std::string_view reasoning_effort, bool show_thinking,
                               std::string_view request_id = {}, std::optional<ServerActivity> activity = {},
                               const PermissionSnapshot& permissions = {});
std::string format_json_approval_request(std::string_view approval_id, std::string_view kind,
                                         std::string_view preview, std::string_view request_id = {},
                                         std::string_view target = {});
std::string format_json_ok(std::string_view method, std::optional<std::size_t> exchanges = std::nullopt,
                           std::optional<std::size_t> rewound = std::nullopt,
                           std::string_view request_id = {});
// Serialize discovered custom agent metadata without file paths, bodies, or secrets.
// 序列化已发现的自定义代理元信息，不包含文件路径、指令正文或敏感信息。
std::string format_agents_json(const std::vector<AgentProfile>& profiles, std::string_view request_id = {});

} // namespace mint（命名空间结束）
