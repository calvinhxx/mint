#include "protocol/events.h"
#include "protocol/request.h"
#include "protocol/status.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace mint {
namespace {

// Keep the existing field order and escape DEL in addition to JSON control characters.
// 保留既有字段顺序，除 JSON 控制字符以外还转义 DEL。
using Json = nlohmann::ordered_json;

std::string encode(const Json& value) {
    auto bytes = value.dump(-1, ' ', false, Json::error_handler_t::replace);
    auto pos = bytes.find('\x7f');
    if (pos == bytes.npos) return bytes;
    std::string safe;
    std::size_t start = 0;
    while (pos != bytes.npos) {
        safe.append(bytes, start, pos - start);
        safe += "\\u007f";
        start = pos + 1;
        pos = bytes.find('\x7f', start);
    }
    safe.append(bytes, start);
    return safe;
}

std::string encode_rpc_result(std::string_view id, Json payload) {
    Json out;
    out["jsonrpc"] = "2.0";
    out["id"] = id.empty() ? Json(nullptr) : Json(id);
    out["result"] = std::move(payload);
    return encode(out);
}

Json record(std::string_view type, std::string_view request_id) {
    Json out{{"schema_version", protocol::schema_version}};
    if (!request_id.empty()) out["request_id"] = request_id;
    out["type"] = type;
    return out;
}

Json budget_json(const BudgetSnapshot& snap) {
    return {{"requests", snap.requests}, {"unconfirmed", snap.unconfirmed}, {"input", snap.input},
            {"cached", snap.cache_complete ? Json(snap.cached) : Json(nullptr)}, {"output", snap.output},
            {"nano_usd", snap.nano_usd}, {"cache_complete", snap.cache_complete}, {"overrun", snap.overrun},
            {"reserved", {{"input", snap.reserved.input}, {"output", snap.reserved.output},
                          {"nano_usd", snap.reserved.nano_usd}}}};
}

Json external_json(const ExternalUsage& ext) {
    return {{"scheduled", ext.scheduled}, {"completed", ext.completed}, {"requests", ext.requests},
            {"calls", ext.calls}};
}

std::int64_t clamp_us(std::chrono::microseconds time) noexcept {
    return time.count() < 0 ? 0 : static_cast<std::int64_t>(time.count());
}

Json arguments_json(const ToolArguments& args);

Json tool_json(const ToolValue& value) {
    return std::visit([]<typename T>(const T& item) -> Json {
        if constexpr (std::is_same_v<T, std::monostate>) {
            return nullptr;
        } else if constexpr (std::is_same_v<T, double>) {
            return std::isfinite(item) ? Json(item) : Json(nullptr);
        } else if constexpr (std::is_same_v<T, ToolBox<ToolArray>>) {
            auto array = Json::array();
            if (item.get())
                for (const auto& element : item->items) array.push_back(tool_json(element));
            return array;
        } else if constexpr (std::is_same_v<T, ToolBox<ToolObject>>) {
            return item.get() ? arguments_json(item->fields) : Json::object();
        } else {
            return item;
        }
    }, value);
}

Json arguments_json(const ToolArguments& args) {
    auto object = Json::object();
    for (const auto& [key, value] : args) object[key] = tool_json(value);
    return object;
}

} // namespace（匿名命名空间）

std::string format_tool_arguments_json(const ToolArguments& args, std::size_t max_bytes) {
    auto out = encode(arguments_json(args));
    if (out.size() > max_bytes) return encode({{"truncated", true}, {"bytes", out.size()}});
    return out;
}

std::string format_hook_payload(std::string_view event, std::string_view model,
                                std::string_view session, std::string_view detail,
                                std::string_view arguments) {
    Json out{{"event", event}, {"model", model}, {"session", session}, {"detail", detail}};
    if (!arguments.empty()) {
        auto args = Json::parse(arguments.begin(), arguments.end(), nullptr, false);
        if (!args.is_object()) throw std::invalid_argument("Expected a JSON object for hook arguments.");
        out["arguments"] = std::move(args);
    }
    return encode(out);
}

namespace {

constexpr std::size_t max_hook_json_bytes = 16384;
constexpr std::size_t max_hook_reason_bytes = 512;
constexpr std::size_t max_hook_system_message_bytes = 1024;
constexpr int max_hook_json_depth = 8;

// Trim leading and trailing ASCII whitespace.
// 去除首尾 ASCII 空白字符。
std::string_view trim_ascii_ws(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                             text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                             text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    return text;
}

// Validate a UTF-8 code point starting at text.front() without depending on core/text.h.
// 在不依赖 core/text.h 的前提下校验 text 首字节起的 UTF-8 码点长度。
std::size_t utf8_unit_size(std::string_view text) noexcept {
    const auto first = static_cast<unsigned char>(text.front());
    if (first < 0x80) return 1;
    if (first < 0xc2 || first > 0xf4) return 0;
    const std::size_t size = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
    if (text.size() < size) return 0;
    const auto second = static_cast<unsigned char>(text[1]);
    if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second > 0x9f) ||
        (first == 0xf0 && second < 0x90) || (first == 0xf4 && second > 0x8f)) {
        return 0;
    }
    for (std::size_t i = 1; i < size; ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xc0u) != 0x80u) return 0;
    }
    return size;
}

// Reject C1 controls, line separators, and bidi override code points.
// 拒绝 C1 控制符、行分隔符及双向文本方向覆盖字符。
bool is_unsafe_unicode_control(std::string_view unit) noexcept {
    if (unit.size() == 2) {
        const auto a = static_cast<unsigned char>(unit[0]);
        const auto b = static_cast<unsigned char>(unit[1]);
        return (a == 0xc2 && b >= 0x80 && b <= 0x9f) || (a == 0xd8 && b == 0x9c);
    }
    if (unit.size() == 3) {
        const auto a = static_cast<unsigned char>(unit[0]);
        const auto b = static_cast<unsigned char>(unit[1]);
        const auto c = static_cast<unsigned char>(unit[2]);
        if (a != 0xe2) return false;
        if (b == 0x80 && (c == 0x8e || c == 0x8f || (c >= 0xa8 && c <= 0xae))) return true;
        return b == 0x81 && c >= 0xa6 && c <= 0xa9;
    }
    return false;
}

// Sanitize hook text for display and truncate cleanly on a UTF-8 code point boundary.
// 清洗钩子文本中的控制字符，并在 UTF-8 码点边界安全截断。
std::string sanitize_hook_text(std::string_view input, std::size_t max_bytes, bool keep_newlines) {
    input = trim_ascii_ws(input);
    std::string out;
    out.reserve(std::min(input.size(), max_bytes));
    while (!input.empty()) {
        const auto first = static_cast<unsigned char>(input.front());
        if (first < 0x80) {
            if (first == '\r') {
                // Collapse CRLF into a single LF or space.
                // 将 CRLF 折叠为单个换行符或空格。
                if (input.size() > 1 && input[1] == '\n') {
                    input.remove_prefix(1);
                    continue;
                }
                if (out.size() + 1 > max_bytes) break;
                out.push_back(keep_newlines ? '\n' : ' ');
            } else if (first == '\n') {
                if (out.size() + 1 > max_bytes) break;
                out.push_back(keep_newlines ? '\n' : ' ');
            } else if (first == '\t') {
                if (out.size() + 1 > max_bytes) break;
                out.push_back(keep_newlines ? '\t' : ' ');
            } else if (first < 0x20 || first == 0x7f) {
                if (out.size() + 1 > max_bytes) break;
                out.push_back('?');
            } else {
                if (out.size() + 1 > max_bytes) break;
                out.push_back(static_cast<char>(first));
            }
            input.remove_prefix(1);
            continue;
        }
        const auto size = utf8_unit_size(input);
        if (!size) {
            if (out.size() + 1 > max_bytes) break;
            out.push_back('?');
            input.remove_prefix(1);
            continue;
        }
        const auto unit = input.substr(0, size);
        if (is_unsafe_unicode_control(unit)) {
            if (out.size() + 1 > max_bytes) break;
            out.push_back('?');
        } else {
            if (out.size() + size > max_bytes) break;
            out.append(unit);
        }
        input.remove_prefix(size);
    }
    return out;
}

} // namespace（匿名命名空间）

HookDecision parse_hook_output(std::string_view output, int exit_code, bool timed_out, int signal) {
    if (timed_out) return {true, "hook timed out.", {}};
    if (signal) return {true, "hook terminated by signal " + std::to_string(signal) + ".", {}};

    const auto trimmed = trim_ascii_ws(output);
    if (!trimmed.empty() && trimmed.front() == '{' && trimmed.size() <= max_hook_json_bytes) {
        // Bound JSON nesting depth before building the DOM.
        // 在构建 DOM 之前限制 JSON 嵌套深度。
        bool too_deep = false;
        const auto bounded = [&](int depth, Json::parse_event_t, Json&) {
            if (depth > max_hook_json_depth) {
                too_deep = true;
                return false;
            }
            return true;
        };
        const auto parsed = Json::parse(trimmed.begin(), trimmed.end(), bounded, false);
        if (!too_deep && !parsed.is_discarded() && parsed.is_object()) {
            std::string reason;
            if (const auto it = parsed.find("reason"); it != parsed.end() && it->is_string()) {
                reason = sanitize_hook_text(it->get_ref<const std::string&>(), max_hook_reason_bytes, false);
            }
            std::string system_message;
            if (const auto it = parsed.find("system_message"); it != parsed.end() && it->is_string()) {
                system_message = sanitize_hook_text(it->get_ref<const std::string&>(),
                                                    max_hook_system_message_bytes, true);
            }
            if (const auto it = parsed.find("decision"); it != parsed.end() && it->is_string()) {
                const auto& decision = it->get_ref<const std::string&>();
                if (decision == "block") {
                    // Explicit "block" blocks even when the hook exits with status 0.
                    // 显式返回 "block" 时，即使退出码为 0 也阻止继续执行。
                    return {true, reason.empty() ? "blocked by hook" : std::move(reason), std::move(system_message)};
                }
                if (decision == "allow") {
                    // Explicit "allow" overrides the exit code and allows execution to continue.
                    // 显式返回 "allow" 时覆盖退出码并允许继续执行。
                    return {false, {}, std::move(system_message)};
                }
            }
            if (exit_code != 0) {
                return {true,
                        reason.empty() ? ("hook exited with code " + std::to_string(exit_code)) : std::move(reason),
                        std::move(system_message)};
            }
            return {false, std::move(reason), std::move(system_message)};
        }
    }

    // Legacy non-JSON fallback preserves plain-text hook warnings and error messages.
    // 非 JSON 兼容回退，保留纯文本钩子警告与错误消息。
    auto sanitized = sanitize_hook_text(trimmed, max_hook_reason_bytes, false);
    if (exit_code == 0) return {false, std::move(sanitized), {}};
    return {true,
            sanitized.empty() ? ("hook exited with code " + std::to_string(exit_code)) : std::move(sanitized),
            {}};
}

std::string format_jsonrpc_result(std::string_view id, std::string_view inner_json) {
    // Wrap an existing JSON payload in a JSON-RPC 2.0 result envelope.
    // 将既有 JSON 载荷封装进 JSON-RPC 2.0 result 信封。
    auto parsed = Json::parse(inner_json.begin(), inner_json.end(), nullptr, false);
    if (parsed.is_discarded()) parsed = Json::object();
    return encode_rpc_result(id, std::move(parsed));
}

std::string format_jsonrpc_error(std::string_view id, int code, std::string_view message) {
    // Emit a JSON-RPC 2.0 error envelope with DEL escaping for single-line safety.
    // 输出 JSON-RPC 2.0 error 信封，并对 DEL 做转义以保证单行安全。
    Json out;
    out["jsonrpc"] = "2.0";
    out["id"] = id.empty() ? Json(nullptr) : Json(id);
    out["error"] = {{"code", code}, {"message", message}};
    return encode(out);
}

std::string format_json_event(const RuntimeEvent& event, std::string_view request_id) {
    Json out;

    const auto header = [&](const char* type) {
        out = record(type, request_id);
        out["turn_id"] = event.turn_id;
        out["sequence"] = event.sequence;
        out["subagent_id"] = event.subagent_id;
        out["elapsed_us"] = clamp_us(event.elapsed);
    };

    std::visit([&]<typename T>(const T& data) {
        if constexpr (std::is_same_v<T, TurnStarted>) {
            header("turn_started");
            out["max_steps"] = data.max_steps;
            out["max_calls"] = data.max_calls;
        } else if constexpr (std::is_same_v<T, InferenceStarted>) {
            header("inference_started");
            out["step"] = data.step;
            out["answer_only"] = data.answer_only;
        } else if constexpr (std::is_same_v<T, InferenceRetry>) {
            header("inference_retry");
            out["step"] = data.step;
            out["next_attempt"] = data.next_attempt;
            out["http_status"] = data.status;
            out["delay_ms"] = data.delay_ms;
        } else if constexpr (std::is_same_v<T, InferenceFinished>) {
            header("inference_finished");
            out["step"] = data.step;
            out["status"] = execution_status_text(data.status);
            out["tool_calls"] = data.tool_calls;
            out["duration_us"] = clamp_us(data.duration);
        } else if constexpr (std::is_same_v<T, ParallelReadsStarted>) {
            header("parallel_reads_started");
            out["step"] = data.step;
            out["workers"] = data.workers;
        } else if constexpr (std::is_same_v<T, ToolStarted>) {
            header("tool_started");
            out["step"] = data.step;
            out["index"] = data.index;
            out["name"] = data.name;
        } else if constexpr (std::is_same_v<T, ToolFinished>) {
            header("tool_finished");
            out["step"] = data.step;
            out["index"] = data.index;
            out["status"] = execution_status_text(data.status);
            out["reused"] = data.reused;
            if (data.duration) out["duration_us"] = clamp_us(*data.duration);
            else out["duration_us"] = nullptr;
        } else if constexpr (std::is_same_v<T, PlanUpdated>) {
            header("plan_updated");
            out["steps"] = data.steps;
            out["completed"] = data.completed;
            out["blocked"] = data.blocked;
            out["active_step"] = data.active_step;
        } else if constexpr (std::is_same_v<T, ParallelSubagentsStarted>) {
            header("parallel_subagents_started");
            out["workers"] = data.workers;
        } else if constexpr (std::is_same_v<T, SubagentStarted>) {
            header("subagent_started");
            out["external"] = data.external;
        } else if constexpr (std::is_same_v<T, SubagentFinished>) {
            header("subagent_finished");
            out["requests"] = data.requests;
            out["calls"] = data.calls;
            out["external"] = data.external;
        } else if constexpr (std::is_same_v<T, BudgetUpdated>) {
            header("budget_updated");
            out["budget"] = budget_json(data.budget);
        } else if constexpr (std::is_same_v<T, TurnFinished>) {
            header("turn_finished");
            out["status"] = turn_status_text(data.status);
            out["budget"] = budget_json(data.budget);
            out["external"] = external_json(data.external);
        } else if constexpr (std::is_same_v<T, SemanticSummaryFinished>) {
            header("semantic_summary_finished");
            out["status"] = execution_status_text(data.status);
            out["usage"] = budget_json(data.usage);
            out["duration_us"] = clamp_us(data.duration);
        } else {
            static_assert(!sizeof(T), "Missing JSON encoder for runtime event");
        }
    }, event.data);
    return encode(out);
}

std::string format_json_delta(std::string_view text, std::string_view request_id) {
    auto out = record("text_delta", request_id);
    out["text"] = text;
    return encode(out);
}

std::string format_json_thinking_delta(std::string_view text, std::string_view request_id) {
    auto out = record("thinking_delta", request_id);
    out["text"] = text;
    return encode(out);
}

namespace {
Json worker_status(const WorkerStatus& worker) {
    return {{"id", worker.id}, {"status", worker.status}, {"depends_on", worker.depends_on},
            {"attempts", worker.attempts}, {"requests", worker.requests}, {"calls", worker.calls}};
}
} // namespace（匿名命名空间）

std::string format_task_status(std::string_view session, std::uint64_t revision, const PausedTask* task) {
    auto out = record("task_status", {});
    out["session"] = session;
    out["revision"] = revision;
    out["task_paused"] = task != nullptr;
    out["durable"] = task && task->durable;
    out["workers"] = Json::array();
    if (task) {
        out["plan_only"] = task->plan_only;
        out["actions"] = task->actions.size();
        out["succeeded"] = task->succeeded;
        out["failed"] = task->failed;
        out["plan_steps"] = task->plan.steps().size();
        for (const auto& worker : task->workers)
            out["workers"].push_back(worker_status(WorkerStatus(worker)));
    }
    return encode(out);
}

std::string format_json_result(const TurnResult& result, const std::optional<TurnUsage>& last_usage,
                               const RunUsage& run_usage, std::string_view model,
                               std::string_view request_id, bool jsonrpc) {
    auto out = record("result", request_id);
    out["status"] = turn_status_text(result.status);
    out["answered"] = result.answered();
    out["answer"] = result.answer;
    out["error"] = result.error;
    out["model"] = model;
    out["connection_failed"] = result.connection_failed;
    if (result.task_paused) out["task_paused"] = true;
    if (const auto& merge = result.worker_merge)
        out["worker_merge"] = {{"accepted", merge->accepted}, {"files", merge->files},
                               {"verified", merge->verified}};
    if (result.durable) {
        out["durable"] = true;
        out["workers"] = Json::array();
        for (const auto& worker : result.workers) out["workers"].push_back(worker_status(worker));
    }
    if (result.publication_uncertain) out["publication_uncertain"] = true;
    if (result.save_failed) out["save_failed"] = true;
    if (result.requires_resume) out["requires_resume"] = true;
    if (!result.session.empty()) out["session"] = result.session;
    if (result.saved_revision) out["saved_revision"] = *result.saved_revision;
    if (result.checkpoint_id) out["checkpoint_id"] = result.checkpoint_id;
    out["budget"] = budget_json(last_usage ? last_usage->budget.snapshot() : BudgetSnapshot{});
    const auto remaining = run_usage.remaining_nano_usd();
    out["run"] = {{"budget", budget_json(run_usage.budget)},
                  {"limit_nano_usd", run_usage.limit_nano_usd ? Json(*run_usage.limit_nano_usd) : Json(nullptr)},
                  {"remaining_nano_usd", remaining ? Json(*remaining) : Json(nullptr)}};
    out["external"] = external_json(result.external);
    return jsonrpc ? encode_rpc_result(request_id, std::move(out)) : encode(out);
}

std::string format_json_error(std::string_view message, std::string_view request_id) {
    auto out = record("error", request_id);
    out["error"] = message;
    return encode(out);
}

namespace {
void describe_server(Json& out, const PermissionSnapshot& rights) {
    out["supported_versions"] = Json::array({protocol::schema_version});
    out["capabilities"] = {{"methods", Json::array({"initialize", "ask", "status", "cancel", "approve",
                                                   "rewind", "reset", "agents/list", "shutdown"})},
                           {"live_status", true}, {"stream", true}, {"approval_rpc", true},
                           {"max_pending", protocol::max_pending}, {"max_line_bytes", protocol::max_line_bytes},
                           {"max_attachments", 4}};
    out["permissions"] = {{"mode", rights.mode}, {"edit", rights.edit}, {"shell", rights.shell},
                          {"sandbox", rights.sandbox}, {"web", rights.web}, {"search", rights.search},
                          {"plan_only", rights.plan_only}, {"granted_files", rights.files},
                          {"granted_commands", rights.commands}, {"granted_jobs", rights.jobs}};
}
} // namespace（匿名命名空间）

std::string format_json_initialized(std::string_view request_id, const PermissionSnapshot& permissions) {
    auto out = record("initialized", request_id);
    describe_server(out, permissions);
    return encode(out);
}

std::string format_json_ready(std::string_view model, std::string_view session, std::size_t exchanges,
                              const PermissionSnapshot& permissions) {
    auto out = record("ready", {});
    out["model"] = model;
    out["session"] = session;
    out["exchanges"] = exchanges;
    describe_server(out, permissions);
    return encode(out);
}

std::string format_json_status(std::string_view model, std::string_view session, std::size_t exchanges,
                               std::string_view reasoning_effort, bool show_thinking,
                               std::string_view request_id, std::optional<ServerActivity> activity,
                               const PermissionSnapshot& permissions) {
    auto out = record("status", request_id);
    out["model"] = model;
    out["session"] = session;
    out["exchanges"] = exchanges;
    out["reasoning_effort"] = reasoning_effort;
    out["show_thinking"] = show_thinking;
    describe_server(out, permissions);
    if (activity) {
        out["busy"] = activity->busy;
        out["active_request_id"] = activity->active_request_id.empty() ? Json(nullptr) : Json(activity->active_request_id);
        out["queued"] = activity->queued;
        out["cancelling"] = activity->cancelling;
        if (!activity->pending_approval_id.empty())
            out["pending_approval_id"] = activity->pending_approval_id;
    }
    return encode(out);
}

std::string format_json_approval_request(std::string_view approval_id, std::string_view kind,
                                         std::string_view preview, std::string_view request_id,
                                         std::string_view target) {
    auto out = record("approval_request", request_id);
    out["approval_id"] = approval_id;
    out["kind"] = kind;
    if (!target.empty()) out["target"] = target;
    out["preview"] = preview;
    return encode(out);
}

std::string format_json_ok(std::string_view method, std::optional<std::size_t> exchanges,
                           std::optional<std::size_t> rewound, std::string_view request_id) {
    auto out = record("ok", request_id);
    out["method"] = method;
    if (exchanges) out["exchanges"] = *exchanges;
    if (rewound) out["rewound"] = *rewound;
    return encode(out);
}

} // namespace mint（命名空间结束）
