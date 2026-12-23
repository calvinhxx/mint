#include "model_capabilities.h"
#include "reasoning_profile.h"

#include <nlohmann/json.hpp>

namespace mint {
namespace {
using Json = nlohmann::json;

std::optional<std::uint64_t> positive_limit(const Json& metadata, const char* name) {
    const auto value = metadata.find(name);
    if (value == metadata.end() || !value->is_number_unsigned()) return {};
    const auto count = value->get<std::uint64_t>();
    if (!count || count > 1'000'000'000) return {};
    return count;
}

ToolSupport tool_support(const Json& metadata) {
    const auto caps = metadata.find("capabilities");
    if (caps == metadata.end() || !caps->is_object()) return ToolSupport::Unknown;
    for (const auto* name : {"tools", "tool_calling", "function_calling", "tool_use"}) {
        const auto it = caps->find(name);
        if (it == caps->end()) continue;
        const auto& flag = it->is_object() && it->contains("supported") ? it->at("supported") : *it;
        if (flag.is_boolean()) return flag.get<bool>() ? ToolSupport::Supported : ToolSupport::Unsupported;
    }
    return ToolSupport::Unknown;
}

std::string_view other_openai_api(std::string_view id) {
    const auto family = [id](std::string_view name) {
        return id == name || (id.starts_with(name) && id[name.size()] == '-');
    };
    if (family("gpt-realtime")) return "Realtime API";
    if (family("gpt-live")) return "Live API";
    if (family("gpt-audio")) return "Audio via Chat Completions";
    if (family("gpt-5-search-api")) return "Search via Chat Completions";
    if (family("gpt-4o-mini-tts") || family("tts")) return "Speech generation";
    if (family("gpt-4o-transcribe") || family("gpt-4o-mini-transcribe") ||
        family("gpt-transcribe") || family("whisper")) return "Audio transcription";
    if (family("gpt-image") || family("dall-e")) return "Image generation";
    if (family("sora")) return "Video generation";
    if (family("text-embedding")) return "Embeddings";
    if (family("text-moderation") || family("omni-moderation")) return "Moderation";
    return {};
}

std::string_view other_google_api(std::string_view id) {
    // Some media models also expose generateContent but cannot honor a text-token budget.
    // 部分媒体模型也提供 generateContent，但无法遵循文本 token 预算。
    const auto variant = [id](std::string_view suffix) {
        const auto pos = id.find(suffix);
        return pos != id.npos && (pos + suffix.size() == id.size() || id[pos + suffix.size()] == '-');
    };
    if (id.starts_with("imagen-") || id.starts_with("nano-banana") ||
        variant("-nano-banana") || variant("-image")) return "Image generation";
    if (id.starts_with("veo-")) return "Video generation";
    if (id.starts_with("lyria-") || variant("-tts") || variant("-audio") || variant("-transcribe")) return "Audio";
    if (variant("-live")) return "Live API";
    if (id.starts_with("embedding-") || variant("-embedding")) return "Embeddings";
    return {};
}
} // namespace（匿名命名空间）

// Use only verified snapshots. A date suffix alone does not establish equivalent pricing.
// 仅匹配已核实的模型快照。日期后缀本身不能证明费率相同。
std::string_view openai_snapshot_base(std::string_view id) {
    static constexpr std::string_view snapshots[] = {
        "gpt-4o-mini-2024-07-18", "gpt-4.1-2025-04-14", "gpt-4.1-mini-2025-04-14",
        "gpt-5.1-2025-11-13", "gpt-5.2-2025-12-11", "gpt-5.2-pro-2025-12-11",
        "gpt-5.4-2026-03-05", "gpt-5.4-pro-2026-03-05", "gpt-5.4-mini-2026-03-17",
        "gpt-5.4-nano-2026-03-17", "gpt-5.5-2026-04-23", "gpt-5.5-pro-2026-04-23"
    };
    for (auto snapshot : snapshots)
        if (snapshot == id) return snapshot.substr(0, snapshot.size() - std::string_view("-YYYY-MM-DD").size());
    return {};
}

ModelCapabilities model_capabilities(Api api, std::string_view base, std::string_view id,
                                     const Json* metadata) {
    ModelCapabilities result;
    if (metadata) {
        result.tools = tool_support(*metadata);
        read_reasoning_capabilities(result, api, *metadata);
        result.max_input_tokens = positive_limit(*metadata, "max_input_tokens");
        result.max_output_tokens = positive_limit(*metadata, "max_output_tokens");
        // Gateway aliases can coexist. A larger value must not erase a stricter window.
        // 兼容网关可能同时返回多个别名，较大的值不能覆盖更严格的窗口限制。
        for (const auto* key : {"context_window", "context_length", "context_tokens"}) {
            const auto limit = positive_limit(*metadata, key);
            if (limit && (!result.context_tokens || *limit < *result.context_tokens))
                result.context_tokens = limit;
        }
        if (!result.max_output_tokens && (api == Api::Messages || api == Api::ChatCompletions))
            result.max_output_tokens = positive_limit(*metadata, "max_tokens");
        if (api == Api::Gemini) {
            const auto input = positive_limit(*metadata, "inputTokenLimit");
            const auto output = positive_limit(*metadata, "outputTokenLimit");
            if (input && (!result.max_input_tokens || input < result.max_input_tokens))
                result.max_input_tokens = input;
            if (output && (!result.max_output_tokens || output < result.max_output_tokens))
                result.max_output_tokens = output;
        }
    }
    // A list entry alone says nothing about function calling. Never infer it from a price.
    // 仅出现在目录中不代表支持函数调用，也不能从价格推断模型能力。
    if (api == Api::Responses && base == openai_base) {
        // Fill missing metadata only for documented models at their official endpoint.
        // 仅在官方端点为文档已确认的模型补齐缺失的能力信息。
        if (id == "gpt-5.4-mini" || id == "gpt-5.4-mini-2026-03-17" ||
            id == "gpt-6-luna" || id == "gpt-6.2-sol" || id == "chat-latest") {
            if (result.tools == ToolSupport::Unknown) result.tools = ToolSupport::Supported;
            if (!result.max_output_tokens) result.max_output_tokens = 128000;
            if (!result.context_tokens)
                result.context_tokens = id == "gpt-6-luna" || id == "gpt-6.2-sol" ? 1050000 : 400000;
        }
        if (id == "gpt-6.2-sol" && !result.max_input_tokens) result.max_input_tokens = 922000;
        if (id == "chat-latest") {
            if (!result.max_input_tokens) result.max_input_tokens = 272000;
            result.image_input = true;
        }
        result.other_api = other_openai_api(id);
    }
    if (api == Api::Gemini) {
        result.other_api = other_google_api(id);
        if (base == google_base && (id == "gemini-3.1-flash-lite" || id == "gemini-3.5-flash-lite" ||
                                    id == "gemini-3.1-pro-preview")) {
            if (result.tools == ToolSupport::Unknown) result.tools = ToolSupport::Supported;
            if (!result.max_input_tokens || *result.max_input_tokens > 1'048'576) result.max_input_tokens = 1'048'576;
            if (!result.max_output_tokens || *result.max_output_tokens > 65'536) result.max_output_tokens = 65'536;
            if (!result.reasoning) result.reasoning = true;
            result.image_input = true;
        }
    }
    return result;
}

} // namespace mint（命名空间结束）
