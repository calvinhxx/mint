#include "openai_chat/chat_completions.h"
#include "common/reasoning.h"
#include "common/tool_json.h"
#include "common/usage.h"
#include "chat_stream.h"

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>
#include <utility>

namespace mint {
namespace {

using Json = nlohmann::json;

Json request_settings(const Turn& turn, const std::string& model) {
    Json body{{"model", model}};
    if (const auto effort = openai_reasoning_effort(turn)) body["reasoning_effort"] = *effort;
    if (!turn.summarizing && !turn.subagent && !turn.output_schema_json.empty()) {
        const auto schema = Json::parse(turn.output_schema_json);
        body["response_format"] = {{"type", "json_schema"},
                                   {"json_schema", {{"name", "mint_output"},
                                                    {"schema", schema},
                                                    {"strict", is_strict_json_schema(schema)}}}};
    }
    // Omit tools on summary and answer-only calls for broad gateway compatibility.
    // 摘要和仅回答请求省略 tools 字段，以兼容更多网关。
    if (turn.summarizing || turn.answer_only) return body;
    auto& tools = body["tools"] = Json::array();
    for (const auto& tool : turn.tools) {
        tools.push_back({{"type", "function"},
                         {"function", {{"name", tool.name},
                                       {"description", tool.description},
                                       {"parameters", tool_schema(tool, false)}}}});
    }
    return body;
}

bool has_choice_output(const Json& response) {
    if (!response.is_object()) return false;
    const auto choices = response.find("choices");
    if (choices == response.end() || !choices->is_array() || choices->empty()) return false;
    const auto& first = choices->at(0);
    if (!first.is_object()) return false;
    const auto message = first.find("message");
    if (message == first.end() || !message->is_object()) return false;
    for (const auto* key : {"content", "refusal", "reasoning_content"}) {
        const auto it = message->find(key);
        if (it != message->end() && it->is_string() && !it->get_ref<const std::string&>().empty()) return true;
    }
    const auto calls = message->find("tool_calls");
    return calls != message->end() && calls->is_array() && !calls->empty();
}

std::string optional_text(const Json& object, const char* key, bool& present) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) return {};
    if (!it->is_string()) throw std::runtime_error("Invalid Chat Completions API message field");
    present = true;
    return it->get<std::string>();
}

std::string string_or(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

ModelReply parse_response(const Json& response) {
    if (!response.is_object()) throw std::runtime_error("Invalid Chat Completions API response");
    const auto choices = response.find("choices");
    if (choices == response.end() || !choices->is_array() || choices->empty())
        throw std::runtime_error("Invalid Chat Completions API response");
    const auto& choice = choices->at(0);
    if (!choice.is_object()) throw std::runtime_error("Invalid Chat Completions API response");
    const auto finish_it = choice.find("finish_reason");
    if (finish_it == choice.end() || !finish_it->is_string())
        throw std::runtime_error("Incomplete Chat Completions API response");
    const auto& finish = finish_it->get_ref<const std::string&>();
    if (finish == "length") throw std::runtime_error("Chat Completions API reached its output limit.");
    if (finish != "stop" && finish != "tool_calls" && finish != "content_filter")
        throw std::runtime_error("Incomplete Chat Completions API response");

    const auto message_it = choice.find("message");
    if (message_it == choice.end() || !message_it->is_object() ||
        string_or(*message_it, "role") != "assistant")
        throw std::runtime_error("Invalid Chat Completions API response");
    const auto& message = *message_it;

    ModelReply reply;
    bool has_content = false;
    bool has_refusal = false;
    bool has_reasoning = false;
    const auto content = optional_text(message, "content", has_content);
    const auto refusal = optional_text(message, "refusal", has_refusal);
    const auto reasoning = optional_text(message, "reasoning_content", has_reasoning);
    if (!content.empty()) reply.text = content;
    if (!refusal.empty()) {
        reply.refused = true;
        if (!reply.text.empty()) reply.text += '\n';
        reply.text += refusal;
    }

    auto replay_calls = Json::array();
    if (const auto calls_it = message.find("tool_calls"); calls_it != message.end() && !calls_it->is_null()) {
        if (!calls_it->is_array()) throw std::runtime_error("Invalid Chat Completions API tool calls");
        for (const auto& item : *calls_it) {
            if (!item.is_object()) throw std::runtime_error("Invalid Chat Completions API tool call");
            if (const auto type_it = item.find("type");
                type_it != item.end() && !type_it->is_null() && *type_it != "function")
                throw std::runtime_error("Unsupported Chat Completions API tool call type");
            const auto id_it = item.find("id");
            const auto fn_it = item.find("function");
            if (id_it == item.end() || !id_it->is_string() ||
                fn_it == item.end() || !fn_it->is_object())
                throw std::runtime_error("Invalid Chat Completions API tool call");
            const auto name_it = fn_it->find("name");
            const auto args_it = fn_it->find("arguments");
            if (name_it == fn_it->end() || !name_it->is_string() ||
                args_it == fn_it->end() || !args_it->is_string())
                throw std::runtime_error("Invalid Chat Completions API tool call");
            const auto& id = id_it->get_ref<const std::string&>();
            const auto& name = name_it->get_ref<const std::string&>();
            const auto& raw_args = args_it->get_ref<const std::string&>();
            auto decoded = decode_tool_call(id, name, raw_args);
            const bool empty_args = raw_args.find_first_not_of(" \t\r\n") == std::string::npos;
            reply.calls.push_back(std::move(decoded));
            replay_calls.push_back({{"id", id},
                                    {"type", "function"},
                                    {"function", {{"name", name}, {"arguments", empty_args ? "{}" : raw_args}}}});
        }
    }
    if ((finish == "tool_calls" && reply.calls.empty()) ||
        (finish == "content_filter" && !reply.calls.empty()))
        throw std::runtime_error("Inconsistent Chat Completions API tool response");
    if (finish == "content_filter") reply.refused = true;
    if (reply.refused && reply.text.find_first_not_of(" \t\r\n") == reply.text.npos)
        reply.text = "The model declined this request.";
    // Preserve only canonical replay fields (including reasoning_content for thinking gateways).
    // 仅保留标准回放字段（含思考模型网关所需的 reasoning_content）。
    if (!reply.calls.empty()) {
        Json assistant{{"role", "assistant"},
                       {"content", has_content ? Json(content) : Json(nullptr)},
                       {"tool_calls", std::move(replay_calls)}};
        if (has_reasoning && !reasoning.empty()) assistant["reasoning_content"] = reasoning;
        reply.replay = Json::array({std::move(assistant)}).dump();
    }
    return reply;
}

} // namespace（匿名命名空间）

ModelReply OpenAIChat::infer(const Turn& turn, TurnBudget& budget, std::size_t context_target) try {
    std::optional<ChatStream> stream;
    stream.emplace(turn);
    Json response;
    bool final_usage = true;
    try {
        const auto reply = exchange(turn, budget, context_target, request_settings(turn, profile().model),
                                    [&](std::string_view data) {
            stream->receive(data);
            return stream->complete();
        },
        [&] { return !stream->has_output(); },
        [&] { stream.emplace(turn); });
        response = reply.event_stream ? stream->finish() : Json::parse(reply.body);
        if (reply.event_stream) final_usage = stream->final_usage();
    } catch (...) {
        // A broken stream can prove an overrun but cannot release a reservation.
        // 中断的流可以证明已经超限，但不能释放预留。
        if (stream && stream->has_usage()) account_openai_usage(stream->partial_response(), budget, Api::ChatCompletions,
                                                                false, stream->has_output());
        throw;
    }
    account_openai_usage(response, budget, Api::ChatCompletions, final_usage, has_choice_output(response));
    return parse_response(response);
} catch (const Json::exception&) {
    // Parser diagnostics can contain raw bytes from the request or response.
    // 解析器的诊断信息可能包含请求或响应中的原始字节。
    throw std::runtime_error("Invalid JSON in Chat Completions API exchange");
}

} // namespace mint（命名空间结束）
