#pragma once

#include <string>

namespace mint {

enum class Api { Responses, CompatibleResponses, ChatCompletions, Messages, Gemini };

inline constexpr auto openai_base = "https://api.openai.com/v1";
inline constexpr auto anthropic_base = "https://api.anthropic.com";
inline constexpr auto google_base = "https://generativelanguage.googleapis.com/v1beta";

constexpr const char* api_protocol_name(Api api) {
    switch (api) {
    case Api::Responses: return "Responses";
    case Api::CompatibleResponses: return "Responses-compatible";
    case Api::ChatCompletions: return "Chat Completions";
    case Api::Messages: return "Messages";
    case Api::Gemini: return "Gemini";
    }
    return "Responses";
}

inline std::string api_endpoint_path(Api api, const std::string& model, bool streaming) {
    switch (api) {
    case Api::Responses:
    case Api::CompatibleResponses: return "/responses";
    case Api::ChatCompletions: return "/chat/completions";
    case Api::Messages: return "/v1/messages";
    case Api::Gemini: return "/models/" + model + (streaming ? ":streamGenerateContent" : ":generateContent");
    }
    return "/responses";
}

constexpr const char* api_models_path(Api api) {
    return api == Api::Messages ? "/v1/models" : "/models";
}

constexpr const char* api_messages_field(Api api) {
    if (api == Api::Gemini) return "contents";
    return api == Api::Messages || api == Api::ChatCompletions ? "messages" : "input";
}

constexpr const char* api_max_tokens_field(Api api) {
    if (api == Api::Gemini) return "maxOutputTokens";
    return api == Api::Messages || api == Api::ChatCompletions ? "max_tokens" : "max_output_tokens";
}

// Optional Responses features are selected locally, without probing a paid endpoint.
// 在本地选择 Responses 可选能力，避免向付费端点发送探测请求。
struct ProviderCapabilities {
    bool strict_tools = false;
    bool tool_choice = false;
    bool parallel_tool_calls = false;
    bool prompt_cache_key = false;
    bool encrypted_reasoning = false;
    bool service_tier = false;
};

constexpr ProviderCapabilities responses_capabilities(Api api) {
    if (api != Api::Responses) return {};
    return {.strict_tools = true, .tool_choice = true, .parallel_tool_calls = true,
            .prompt_cache_key = true, .encrypted_reasoning = true, .service_tier = true};
}

} // namespace mint（命名空间结束）
