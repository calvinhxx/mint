#include "openai/openai.h"
#include "core/cancellation.h"
#include "common/reasoning.h"
#include "common/tool_json.h"
#include "common/usage.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

using Json = nlohmann::json;

std::string cache_key(const Turn& turn) {
    if (turn.summarizing) return "mint-summary-v1";
    if (turn.subagent) return "mint-subagent-v1";
    bool has_writes = false;
    bool has_shell = false;
    bool has_delegate = false;
    for (const auto& tool : turn.tools) {
        if (tool.access == ToolAccess::Write) has_writes = true;
        if (tool.access == ToolAccess::Execute) has_shell = true;
        if (tool.name == "delegate_task") has_delegate = true;
    }
    const auto mode = has_shell ? (has_writes ? "edit-shell" : "shell")
                                : (has_writes ? "edit" : "readonly");
    return std::string("mint-") + mode + (has_delegate ? "-delegate-v1" : "-v1");
}

Json request_settings(const Turn& turn, const ModelProfile& profile,
                      const ProviderCapabilities& caps) {
    Json body{{"model", profile.model}, {"instructions", turn.instructions}, {"store", false}};
    if (caps.service_tier) body["service_tier"] = "default";
    if (caps.encrypted_reasoning) body["include"] = Json::array({"reasoning.encrypted_content"});
    if (caps.prompt_cache_key) body["prompt_cache_key"] = cache_key(turn);
    if (turn.summarizing) return body;
    if (const auto effort = openai_reasoning_effort(turn)) body["reasoning"]["effort"] = *effort;
    if (caps.encrypted_reasoning && request_thinking_summary(turn, profile))
        body["reasoning"]["summary"] = "auto";
    if (!turn.subagent && !turn.output_schema_json.empty()) {
        const auto schema = Json::parse(turn.output_schema_json);
        body["text"]["format"] = {{"type", "json_schema"},
                                  {"name", "mint_output"},
                                  {"schema", schema},
                                  {"strict", is_strict_json_schema(schema)}};
    }
    if (caps.parallel_tool_calls) body["parallel_tool_calls"] = !turn.answer_only;
    if (turn.answer_only && !caps.tool_choice) return body;
    if (turn.answer_only) body["tool_choice"] = "none";
    auto& tools = body["tools"] = Json::array();
    for (const auto& tool : turn.tools) {
        Json function{{"type", "function"}, {"name", tool.name}, {"description", tool.description},
                      {"parameters", tool_schema(tool, caps.strict_tools)}};
        if (caps.strict_tools) function["strict"] = true;
        tools.push_back(std::move(function));
    }
    return body;
}

void account_usage(const Json& response, TurnBudget& budget, bool complete = true) {
    const auto output = response.find("output");
    account_openai_usage(response, budget, Api::Responses, complete, output != response.end() && !output->empty());
}

std::string string_or(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

bool is_transient_error(const Json& error) {
    if (!error.is_object()) return false;
    for (const char* key : {"type", "code"}) {
        const auto code = string_or(error, key);
        if (code == "rate_limit_exceeded" || code == "server_error" || code == "overloaded")
            return true;
    }
    return false;
}

bool is_max_output_tokens(const Json& response) {
    const auto details = response.find("incomplete_details");
    return details != response.end() && details->is_object() &&
           string_or(*details, "reason") == "max_output_tokens";
}

ModelReply parse_response(const Json& response) {
    if (string_or(response, "status") == "incomplete" && is_max_output_tokens(response))
        throw std::runtime_error("Responses API reached its output limit.");
    if (!response.contains("status") || response.at("status") != "completed" ||
        !response.contains("output") || !response.at("output").is_array())
        throw std::runtime_error("Invalid or incomplete model response");

    const auto& output = response.at("output");
    ModelReply reply;
    for (const auto& item : output) {
        const auto type = string_or(item, "type");
        if (type == "function_call") {
            const auto args = Json::parse(item.at("arguments").get_ref<const std::string&>());
            reply.calls.push_back({string_or(item, "call_id"), string_or(item, "name"), decode_arguments(args)});
        } else if (type == "message") {
            for (const auto& part : item.at("content")) {
                const auto kind = string_or(part, "type");
                if (kind != "output_text" && kind != "refusal") continue;
                if (kind == "refusal") reply.refused = true;
                if (!reply.text.empty()) reply.text += '\n';
                reply.text += part.at(kind == "output_text" ? "text" : "refusal").get_ref<const std::string&>();
            }
        }
    }
    if (reply.refused && reply.text.find_first_not_of(" \t\r\n") == reply.text.npos)
        reply.text = "The model declined this request.";
    if (!reply.calls.empty()) reply.replay = output.dump();
    return reply;
}

int index_or(const Json& event, const char* key) {
    const auto it = event.find(key);
    if (it == event.end() || !it->is_number_integer()) return 0;
    return it->get<int>();
}

// Deltas are previews. Only a completed response can supply executable calls or replay data.
// 增量文字仅用于预览。只有完整成功的响应才能提供可执行的工具调用和回放数据。
class ResponseStream {
public:
    ResponseStream(const Turn& turn, TurnBudget& budget) : turn_(turn), budget_(budget) {}

    void receive(std::string_view data) {
        check_cancelled(turn_.cancelled);
        if (data.empty() || data == "[DONE]") return;
        if (result_) throw std::runtime_error("Unexpected event after response completion");
        const auto event = Json::parse(data);
        const auto& type = event.at("type").get_ref<const std::string&>();
        if (type == "response.completed") {
            account_usage(event.at("response"), budget_);
            accounted_ = true;
            result_ = parse_response(event.at("response"));
        } else if (type == "response.failed" || type == "error" || type == "response.incomplete") {
            bool transient = false;
            if (const auto err = event.find("error"); err != event.end() && is_transient_error(*err))
                transient = true;
            if (const auto resp = event.find("response"); resp != event.end() && resp->is_object()) {
                partial_response_ = *resp;
                if (const auto err = resp->find("error"); err != resp->end() && is_transient_error(*err))
                    transient = true;
                account_usage(*partial_response_, budget_, false);
                accounted_ = true;
            }
            if (type == "response.incomplete" && partial_response_ && is_max_output_tokens(*partial_response_))
                throw std::runtime_error("Responses API reached its output limit.");
            if (transient) throw ProviderUnavailable("Model response failed or was incomplete");
            throw std::runtime_error("Model response failed or was incomplete");
        } else if (type == "response.reasoning_summary_text.delta" || type == "response.reasoning_text.delta") {
            const auto& delta = event.at("delta").get_ref<const std::string&>();
            if (!delta.empty()) {
                saw_output_ = true;
                if (turn_.thinking_delta) turn_.thinking_delta(delta);
            }
        } else if (type == "response.output_text.delta" || type == "response.refusal.delta") {
            const auto& delta = event.at("delta").get_ref<const std::string&>();
            if (delta.empty()) return;
            saw_output_ = true;
            if (!turn_.text_delta) return;
            const auto part = std::pair{index_or(event, "output_index"), index_or(event, "content_index")};
            if (last_part_ && *last_part_ != part) turn_.text_delta("\n");
            last_part_ = part;
            turn_.text_delta(delta);
        }
    }

    bool complete() const { return result_.has_value(); }
    bool has_output() const { return saw_output_ || accounted_ || partial_response_.has_value(); }
    bool accounted() const { return accounted_; }
    const Json* partial_response() const { return partial_response_ ? &*partial_response_ : nullptr; }

    ModelReply finish() {
        if (!result_) throw std::runtime_error("Model response stream ended before completion");
        return std::move(*result_);
    }

private:
    const Turn& turn_;
    TurnBudget& budget_;
    std::optional<std::pair<int, int>> last_part_;
    std::optional<Json> partial_response_;
    bool saw_output_ = false;
    bool accounted_ = false;
    std::optional<ModelReply> result_;
};

} // namespace（匿名命名空间）

ModelReply OpenAIResponses::infer(const Turn& turn, TurnBudget& budget, std::size_t context_target) try {
    std::optional<ResponseStream> stream;
    stream.emplace(turn, budget);
    HttpResponse reply;
    try {
        reply = exchange(turn, budget, context_target, request_settings(turn, profile(), capabilities_),
                         [&](std::string_view data) {
            stream->receive(data);
            return stream->complete();
        },
        [&] { return !stream->has_output(); },
        [&] { stream.emplace(turn, budget); });
    } catch (...) {
        // Account any observed partial usage before propagating stream failures.
        // 在传播流式异常前先结算已观测到的部分用量。
        if (stream && !stream->accounted() && stream->partial_response())
            account_usage(*stream->partial_response(), budget, false);
        throw;
    }
    if (reply.event_stream) return stream->finish();
    const auto response = Json::parse(reply.body);
    account_usage(response, budget);
    return parse_response(response);
} catch (const Json::exception&) {
    // Parser diagnostics can contain raw bytes from the request or response.
    // 解析器的诊断信息可能包含请求或响应中的原始字节。
    throw std::runtime_error("Invalid JSON in Responses API exchange");
}

} // namespace mint（命名空间结束）
