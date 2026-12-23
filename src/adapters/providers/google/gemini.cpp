#include "google/gemini.h"
#include "google/gemini_usage.h"
#include "common/reasoning.h"
#include "common/tool_json.h"
#include "core/cancellation.h"

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <utility>

namespace mint {
namespace {

using Json = nlohmann::json;

Json thinking_settings(const Turn& turn, const ModelProfile& profile) {
    Json config = Json::object();
    if (request_thinking_summary(turn, profile)) config["includeThoughts"] = true;
    if (turn.reasoning_effort == ReasoningEffort::Default) return config;
    // generateContent accepts one of the level and token-budget controls, never both.
    // generateContent 的档位与 token 预算只能选择一种，不能同时发送。
    if (profile.reasoning_profile.control == ReasoningControl::ThinkingLevel) {
        switch (turn.reasoning_effort) {
        case ReasoningEffort::Minimal: config["thinkingLevel"] = "MINIMAL"; break;
        case ReasoningEffort::Low: config["thinkingLevel"] = "LOW"; break;
        case ReasoningEffort::Medium: config["thinkingLevel"] = "MEDIUM"; break;
        case ReasoningEffort::High: config["thinkingLevel"] = "HIGH"; break;
        case ReasoningEffort::XHigh: config["thinkingLevel"] = "XHIGH"; break;
        default: throw std::runtime_error("Unsupported Gemini thinking level.");
        }
    } else {
        switch (turn.reasoning_effort) {
        case ReasoningEffort::Off: config["thinkingBudget"] = 0; break;
        case ReasoningEffort::Low: config["thinkingBudget"] = 1024; break;
        case ReasoningEffort::Medium: config["thinkingBudget"] = 4096; break;
        case ReasoningEffort::High: config["thinkingBudget"] = 8192; break;
        default: throw std::runtime_error("Unsupported Gemini thinking budget.");
        }
    }
    return config;
}

Json request_settings(const Turn& turn, const ModelProfile& profile) {
    Json body{{"systemInstruction", {{"parts", Json::array({{{"text", turn.instructions}}})}}}};
    // Gemini 4 can charge 1.25x for new cache writes. Reads remain eligible when writes are disabled.
    // Gemini 4 新增缓存写入可能按 1.25 倍计费。停用写入后仍可读取已有缓存。
    const bool gemini4 = profile.model.starts_with("gemini-4-") || profile.model == "gemini-helium";
    if (gemini4 && profile.price.write * 4 < profile.price.input * 5)
        body["cacheControl"] = {{"mode", "OFF"}};
    if (turn.summarizing) return body;
    if (auto thinking = thinking_settings(turn, profile); !thinking.empty())
        body["generationConfig"]["thinkingConfig"] = std::move(thinking);
    if (!turn.subagent && !turn.output_schema_json.empty()) {
        const auto schema = Json::parse(turn.output_schema_json);
        body["generationConfig"]["responseMimeType"] = "application/json";
        body["generationConfig"]["responseJsonSchema"] = schema;
    }
    if (turn.tools.empty()) return body;
    if (turn.answer_only)
        body["toolConfig"] = {{"functionCallingConfig", {{"mode", "NONE"}}}};
    auto declarations = Json::array();
    for (const auto& tool : turn.tools) {
        declarations.push_back({{"name", tool.name}, {"description", tool.description},
                                {"parametersJsonSchema", tool_schema(tool, false)}});
    }
    body["tools"] = Json::array({{{"functionDeclarations", std::move(declarations)}}});
    return body;
}

[[noreturn]] void malformed() {
    throw std::runtime_error("Invalid Gemini API response");
}

bool blocked(std::string_view reason) {
    return reason == "SAFETY" || reason == "RECITATION" || reason == "BLOCKLIST" ||
           reason == "PROHIBITED_CONTENT" || reason == "SPII";
}

std::string string_or(const Json& object, const char* key, std::string_view fallback = {}) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return std::string(fallback);
    return it->get<std::string>();
}

bool bool_or(const Json& object, const char* key) noexcept {
    const auto it = object.find(key);
    return it != object.end() && it->is_boolean() && it->get<bool>();
}

// Buffered responses and SSE chunks use the same candidate structure. Only STOP allows tool execution.
// 普通响应与 SSE 分片使用相同的候选结构。仅在收到 STOP 后才允许执行工具。
class Response {
public:
    explicit Response(const Turn& turn) : turn_(turn) {}

    void receive(Json message, bool preview) {
        check_cancelled(turn_.cancelled);
        if (!message.is_object()) malformed();
        if (const auto err = message.find("error"); err != message.end()) {
            bool transient = false;
            if (err->is_object()) {
                const auto status = string_or(*err, "status");
                if (status == "RESOURCE_EXHAUSTED" || status == "UNAVAILABLE" || status == "INTERNAL")
                    transient = true;
            }
            if (transient) throw ProviderUnavailable("Gemini API stream reported an error");
            malformed();
        }
        if (const auto feedback = message.find("promptFeedback"); feedback != message.end() && feedback->is_object()) {
            const auto reason = string_or(*feedback, "blockReason");
            if (!reason.empty() && reason != "BLOCK_REASON_UNSPECIFIED") {
                if (finished_ || !parts_.empty()) malformed();
                reply_.refused = finished_ = true;
            }
        }
        auto candidates = message.find("candidates");
        if (candidates == message.end()) return;
        if (!candidates->is_array()) malformed();
        if (candidates->empty()) return;
        if (finished_ || candidates->size() != 1) malformed();
        auto& candidate = candidates->front();
        if (!candidate.is_object() || (candidate.contains("index") && candidate.at("index") != 0)) malformed();
        const auto reason = string_or(candidate, "finishReason");
        if (reason == "MAX_TOKENS") {
            // A model may spend its entire allowance thinking. Never execute a truncated call.
            // 模型可能把全部额度用于思考。不得执行被截断的调用。
            limited_ = finished_ = true;
            return;
        }
        if (blocked(reason)) reply_.refused = true;
        else if (!reason.empty() && reason != "FINISH_REASON_UNSPECIFIED" && reason != "STOP")
            throw std::runtime_error("Incomplete Gemini API response");
        finished_ = reply_.refused || reason == "STOP";

        auto content = candidate.find("content");
        if (content == candidate.end()) return;
        if (!content->is_object() || string_or(*content, "role", "model") != "model") malformed();
        auto parts = content->find("parts");
        if (parts == content->end()) return;
        if (!parts->is_array()) malformed();
        for (auto& part : *parts) {
            check_cancelled(turn_.cancelled);
            append(part, preview && !reply_.refused);
            parts_.push_back(std::move(part));
        }
    }

    bool complete() const { return finished_; }
    bool has_output() const { return limited_ || !parts_.empty(); }

    ModelReply finish() {
        check_cancelled(turn_.cancelled);
        if (!finished_) throw std::runtime_error("Gemini response ended before completion");
        if (limited_) throw std::runtime_error("Gemini API reached its output limit.");
        if (reply_.refused) {
            if (!reply_.calls.empty()) malformed();
            reply_.text = "The model declined this request.";
        } else if (!reply_.calls.empty()) {
            // Keep every signature on its original part. Synthetic IDs belong only to Mint.
            // 每个签名保留在原内容块上。合成的调用编号仅供 Mint 内部使用。
            reply_.replay = Json{{"role", "model"}, {"parts", std::move(parts_)}}.dump();
        } else if (reply_.text.empty()) throw std::runtime_error("Empty answer from Gemini");
        return std::move(reply_);
    }

private:
    void append(const Json& part, bool preview) {
        if (!part.is_object() || (part.contains("thoughtSignature") && !part.at("thoughtSignature").is_string()))
            malformed();
        const bool thought = bool_or(part, "thought");
        if (const auto call = part.find("functionCall"); call != part.end()) {
            if (thought || part.contains("text") || !call->is_object() || call->contains("partialArgs") ||
                bool_or(*call, "willContinue")) malformed();
            const auto name = call->at("name").get<std::string>();
            const auto id = call->contains("id") ? call->at("id").get<std::string>() :
                "gemini_" + std::to_string(turn_.steps.size()) + "_" + std::to_string(parts_.size());
            if (name.empty() || id.empty()) malformed();
            const auto args = call->find("args");
            reply_.calls.push_back({id, name, args == call->end() ? ToolArguments{} : decode_arguments(*args)});
        } else if (const auto text = part.find("text"); text != part.end()) {
            const auto& delta = text->get_ref<const std::string&>();
            if (thought) {
                if (preview && !delta.empty() && turn_.thinking_delta) turn_.thinking_delta(delta);
                return;
            }
            if (delta.empty()) return;
            reply_.text += delta;
            if (preview && turn_.text_delta) turn_.text_delta(delta);
        } else if (!part.contains("thoughtSignature")) malformed();
    }

    const Turn& turn_;
    Json parts_ = Json::array();
    ModelReply reply_;
    bool finished_ = false;
    bool limited_ = false;
};

} // namespace（匿名命名空间）

ModelReply Gemini::infer(const Turn& turn, TurnBudget& budget, std::size_t context_target) try {
    GeminiUsage usage;
    std::optional<Response> response;
    response.emplace(turn);
    const auto receive = [&](std::string_view data, bool preview) {
        auto message = Json::parse(data);
        usage.observe(message);
        response->receive(std::move(message), preview);
    };
    try {
        const auto reply = exchange(turn, budget, context_target, request_settings(turn, profile()), [&](std::string_view data) {
            // A final usage-only chunk may follow the candidate's finish reason.
            // 候选结果结束后仍可能收到仅包含用量的末尾分片。
            if (data == "[DONE]") return true;
            if (!data.empty()) receive(data, true);
            return false;
        },
        [&] { return !response->has_output(); },
        [&] {
            usage = GeminiUsage{};
            response.emplace(turn);
        });
        if (!reply.event_stream) receive(reply.body, false);
    } catch (...) {
        if (response) usage.finish(budget, false, response->has_output());
        throw;
    }
    usage.finish(budget, response->complete(), response->has_output());
    return response->finish();
} catch (const Json::exception&) {
    // Parser errors can contain private tool arguments, thoughts or signatures.
    // 解析异常可能包含私密的工具参数、思考内容或签名。
    throw std::runtime_error("Invalid JSON in Gemini API exchange");
}

} // namespace mint（命名空间结束）
