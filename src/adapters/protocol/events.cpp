#include "protocol/events.h"
#include "protocol/request.h"
#include "protocol/status.h"

#include <nlohmann/json.hpp>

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

std::string format_json_result(const TurnResult& result, const std::optional<TurnUsage>& last_usage,
                               const RunUsage& run_usage, std::string_view model,
                               std::string_view request_id) {
    auto out = record("result", request_id);
    out["status"] = turn_status_text(result.status);
    out["answered"] = result.answered();
    out["answer"] = result.answer;
    out["error"] = result.error;
    out["model"] = model;
    out["connection_failed"] = result.connection_failed;
    if (result.task_paused) out["task_paused"] = true;
    out["budget"] = budget_json(last_usage ? last_usage->budget.snapshot() : BudgetSnapshot{});
    const auto remaining = run_usage.remaining_nano_usd();
    out["run"] = {{"budget", budget_json(run_usage.budget)},
                  {"limit_nano_usd", run_usage.limit_nano_usd ? Json(*run_usage.limit_nano_usd) : Json(nullptr)},
                  {"remaining_nano_usd", remaining ? Json(*remaining) : Json(nullptr)}};
    out["external"] = external_json(result.external);
    return encode(out);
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
                                                   "rewind", "reset", "shutdown"})},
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
