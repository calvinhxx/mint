#include "catalog/model_capabilities.h"
#include "catalog/reasoning_profile.h"
#include "common/model_id.h"
#include "support/check.h"

#include <nlohmann/json.hpp>

using mint::test::check;

namespace {
void reasoning_controls() {
    using namespace mint;
    using enum ReasoningEffort;
    using Levels = std::vector<ReasoningEffort>;
    const auto resolve = [](Api api, std::string_view id, const nlohmann::json& metadata = {}) {
        return reasoning_profile(api, id, model_capabilities(api, "local", id, &metadata));
    };
    const auto luna = resolve(Api::Responses, "gpt-6-luna");
    check(luna.known && luna.levels == Levels{Off, Low, Medium, High, XHigh, Max} && luna.recommended == Medium);
    check(resolve(Api::ChatCompletions, "gpt-6-luna").levels == Levels{Off});
    check(!resolve(Api::CompatibleResponses, "gpt-6-luna").known);
    check(resolve(Api::Responses, "gpt-6.2-sol").levels == Levels{Low, Medium, High, XHigh, Max});
    check(resolve(Api::Responses, "gpt-5.4-mini-2026-03-17").recommended == Off);
    check(!resolve(Api::Responses, "gpt-5.4-mini-2026-03-18").known);
    check(resolve(Api::Responses, "gpt-5").allows(Minimal));
    check(!resolve(Api::Responses, "gpt-5.4-mini").allows(Minimal));
    const auto plain = resolve(Api::Responses, "gpt-4.1");
    check(plain.known && plain.levels.empty() && plain.allows(Default) && !plain.allows(Off));
    const auto unlisted = resolve(Api::CompatibleResponses, "future", {{"reasoning", true}});
    check(!unlisted.known && unlisted.allows(High));

    // Preserve the provider's exact subset, normalize order and reject unrecognized labels.
    // 保留服务商声明的档位子集，统一顺序并忽略无法识别的标签。
    const auto alias = resolve(Api::CompatibleResponses, "custom", nlohmann::json::parse(R"({
        "supported_reasoning_efforts":["high",{"effort":"low"},"high","bogus",null,0,"none"],
        "default_reasoning_effort":"high"
    })"));
    check(alias.known && alias.levels == Levels{Off, Low, High} && alias.recommended == High);
    const auto listed = resolve(Api::Responses, "named", nlohmann::json::parse(R"({
        "supportedReasoningEfforts":[{"reasoningEffort":"medium"}],"defaultReasoningEffort":"medium"
    })"));
    check(listed.known && listed.levels == Levels{Medium} && listed.recommended == Medium);
    const auto limited = resolve(Api::Responses, "gpt-5.4", nlohmann::json::parse(R"({
        "capabilities":{"reasoning":{"supported":true,"levels":["low","max","medium"],"default":"max"}}
    })"));
    check(limited.levels == Levels{Low, Medium} && !limited.recommended);
    auto denial = nlohmann::json::parse(R"({
        "capabilities":{"reasoning":false},"reasoning":true,"supported_reasoning_efforts":["low"]
    })");
    check(resolve(Api::Responses, "gpt-6-luna", denial).levels.empty());
    check(resolve(Api::Responses, "gpt-6-luna", {{"supported_reasoning_efforts", "invalid"}}).allows(High));

    const auto gemini = resolve(Api::Gemini, "gemini-3.1-flash-lite");
    check(gemini.control == ReasoningControl::ThinkingLevel && gemini.recommended == Minimal &&
          gemini.levels == Levels{Minimal, Low, Medium, High});
    check(resolve(Api::Gemini, "gemini-3.1-flash-lite", {{"thinking", false}}).levels.empty());
    check(resolve(Api::Gemini, "gemini-3-pro-preview").levels == Levels{Low, High});
    check(!resolve(Api::Gemini, "gemini-3.1-pro-preview").allows(Minimal));
    check(resolve(Api::Gemini, "gemini-4-neon").allows(XHigh));
    check(resolve(Api::Gemini, "gemini-2.5-flash").control == ReasoningControl::Standard);
    check(!resolve(Api::Gemini, "gemini-2.5-pro").allows(Off));

    const auto sonnet = resolve(Api::Messages, "claude-sonnet-5-5");
    check(sonnet.control == ReasoningControl::Adaptive && !sonnet.allows(Off) && sonnet.allows(Max));
    check(!resolve(Api::Messages, "claude-opus-4-6").allows(XHigh));
    check(resolve(Api::Messages, "claude-sonnet-4-5").control == ReasoningControl::Standard);
    const auto future = resolve(Api::Messages, "future", nlohmann::json::parse(R"({
        "capabilities":{
            "thinking":{"supported":true,"types":{"adaptive":{"supported":true},"disabled":{"supported":false}}},
            "effort":{"supported":true,"low":{"supported":true},"medium":{"supported":false},"max":{"supported":true}}
        }
    })"));
    check(future.known && future.control == ReasoningControl::Adaptive && future.levels == Levels{Low, Max});
    const auto legacy = nlohmann::json::parse(R"({
        "capabilities":{"effort":{"supported":false},"thinking":{"supported":true,
            "types":{"enabled":{"supported":true},"disabled":{"supported":false}}}}
    })");
    check(resolve(Api::Messages, "old", legacy).levels == Levels{Low, Medium, High});
    check(resolve(Api::Messages, "claude-sonnet-5-5", legacy).levels.empty());
}
} // namespace（匿名命名空间）

int main() {
    using namespace mint;
    reasoning_controls();
    using Json = nlohmann::json;
    const auto basic = model_capabilities(Api::Responses, openai_base, "future-model");
    check(basic.tools == ToolSupport::Unknown && basic.incompatibility().empty());
    check(!basic.max_input_tokens && !basic.max_output_tokens && !basic.context_tokens);
    check(!model_capabilities(Api::Responses, openai_base, "text-embedding-3-large").incompatibility().empty());
    check(model_capabilities(Api::CompatibleResponses, "local", "text-embedding-alias").incompatibility().empty());
    for (const auto* id : {"gpt-audio-1.5", "gpt-live-1.1", "gpt-realtime-2.1-mini", "gpt-5-search-api",
                           "gpt-4o-mini-transcribe-2025-12-15", "gpt-4o-transcribe-diarize", "tts-1-1106",
                           "gpt-transcribe", "gpt-4o-mini-tts", "gpt-image-2.6-flare", "omni-moderation-latest"}) {
        const auto specialized = model_capabilities(Api::Responses, openai_base, id);
        check(!specialized.other_api.empty() && !specialized.incompatibility().empty());
        check(model_capabilities(Api::CompatibleResponses, openai_base, id).incompatibility().empty());
        check(model_capabilities(Api::Responses, "local", id).incompatibility().empty());
    }
    check(model_capabilities(Api::Responses, openai_base, "gpt-audiobook").incompatibility().empty());
    const auto chat = model_capabilities(Api::Responses, openai_base, "chat-latest");
    check(chat.tools == ToolSupport::Supported && chat.context_tokens == 400000 &&
          chat.max_input_tokens == 272000 && chat.max_output_tokens == 128000);
    const auto known = model_capabilities(Api::Responses, openai_base, "gpt-5.4-mini");
    check(known.tools == ToolSupport::Supported && known.max_output_tokens == 128000 && known.context_tokens == 400000);
    check(model_capabilities(Api::Responses, openai_base, "gpt-6-luna").context_tokens == 1050000);
    check(model_capabilities(Api::Responses, openai_base, "gpt-6.2-sol").max_input_tokens == 922000);
    check(!model_capabilities(Api::Responses, "local", "gpt-6-luna").context_tokens);
    check(model_capabilities(Api::Responses, "local", "gpt-5.4-mini").tools == ToolSupport::Unknown);
    const auto limited = Json::parse(R"({"max_output_tokens":128,"capabilities":{"tools":false}})");
    const auto explicit_caps = model_capabilities(Api::Responses, openai_base, "gpt-5.4-mini", &limited);
    check(explicit_caps.tools == ToolSupport::Unsupported && explicit_caps.max_output_tokens == 128);

    for (const auto* key : {"context_window", "context_length", "context_tokens"}) {
        const Json custom{{key, 8192u}};
        const auto local = model_capabilities(Api::CompatibleResponses, "local", "custom", &custom);
        check(local.context_tokens == 8192 && !local.max_input_tokens && !local.max_output_tokens);
        check(model_capabilities(Api::Responses, openai_base, "chat-latest", &custom).context_tokens == 8192);
    }
    const auto aliases = Json::parse(R"({"context_window":16384,"context_length":8192,"context_tokens":32000})");
    check(model_capabilities(Api::Messages, anthropic_base, "custom", &aliases).context_tokens == 8192);
    const auto malformed = Json::parse(R"({"context_window":0,"context_length":"8192","context_tokens":1000000001})");
    check(!model_capabilities(Api::Responses, openai_base, "custom", &malformed).context_tokens);

    // Server-side tools are independent from Mint's client-side function calls.
    // 服务端工具和 Mint 的客户端函数调用是两种独立能力。
    auto details = Json::parse(R"({"max_input_tokens":123456,"max_tokens":2000,
        "capabilities":{"server_tools":{"supported":true}}})");
    auto caps = model_capabilities(Api::Messages, anthropic_base, "custom", &details);
    check(caps.max_input_tokens == 123456 && caps.max_output_tokens == 2000);
    check(caps.tools == ToolSupport::Unknown);
    check(model_capabilities(Api::ChatCompletions, "local", "custom", &details).max_output_tokens == 2000);
    check(!model_capabilities(Api::Responses, openai_base, "custom", &details).max_output_tokens);

    details = Json::parse(R"({"max_output_tokens":15,"capabilities":{"tool_calling":{"supported":true}}})");
    caps = model_capabilities(Api::CompatibleResponses, "local", "custom", &details);
    check(caps.tools == ToolSupport::Supported && !caps.incompatibility().empty());
    details["max_output_tokens"] = 16u;
    check(model_capabilities(Api::CompatibleResponses, "local", "custom", &details).incompatibility().empty());
    details = Json::parse(R"({"max_tokens":-2,"max_input_tokens":0,"capabilities":{"tools":false}})");
    caps = model_capabilities(Api::Messages, anthropic_base, "custom", &details);
    check(!caps.max_input_tokens && !caps.max_output_tokens);
    check(caps.tools == ToolSupport::Unsupported && !caps.incompatibility().empty());
    const auto gemini = model_capabilities(Api::Gemini, google_base, "gemini-3.1-flash-lite");
    check(gemini.tools == ToolSupport::Supported && gemini.reasoning == true && gemini.image_input == true);
    check(gemini.max_input_tokens == 1'048'576 && gemini.max_output_tokens == 65'536);
    check(!model_capabilities(Api::Gemini, "local", "gemini-3.1-flash-lite").max_input_tokens);
    details = Json::parse(R"({"inputTokenLimit":32000,"outputTokenLimit":32,"thinking":false,
                              "max_input_tokens":64000,"max_output_tokens":16,"capabilities":{"tools":false}})");
    const auto configured = model_capabilities(Api::Gemini, google_base, "gemini-3.1-flash-lite", &details);
    check(configured.max_input_tokens == 32000 && configured.max_output_tokens == 16);
    check(configured.tools == ToolSupport::Unsupported && configured.reasoning == false);
    for (const auto* id : {"gemini-3-pro-image", "gemini-nano-banana-3", "imagen-4.0-generate-001",
                           "gemini-3.1-flash-tts-preview", "gemini-embedding-001", "gemini-3.8-live"}) {
        check(!model_capabilities(Api::Gemini, google_base, id).incompatibility().empty());
    }
    check(model_capabilities(Api::Gemini, "local", "gemini-livecode").incompatibility().empty());
    check(valid_model_id("org/model:latest") && !valid_model_id("bad\nmodel") && !valid_model_id("-flag"));
}
