#include "google/gemini_codec.h"

#include <nlohmann/json.hpp>

#include <stdexcept>

namespace mint {
namespace {
using Json = nlohmann::json;

// Match the original call part even when a signature or a thought precedes it.
// 即使签名或思考块排在前面，也按原顺序匹配函数调用块。
Json gemini_result(const Json& replay, std::size_t& part, const ToolResult& result, const std::string& output) {
    const auto& parts = replay.at("parts");
    while (part < parts.size() && !parts.at(part).contains("functionCall")) ++part;
    const auto& call = parts.at(part++).at("functionCall");
    Json response{{"name", call.at("name")}, {"response", {{result.failed ? "error" : "output", output}}}};
    if (call.contains("id")) {
        if (call.at("id") != result.call_id) throw std::logic_error("Gemini function response order mismatch.");
        response["id"] = result.call_id;
    }
    return {{"functionResponse", std::move(response)}};
}

class GeminiCodec final : public WireCodec {
public:
    Api api() const noexcept override { return Api::Gemini; }
    bool needs_candidate_finalize() const noexcept override { return true; }

    Json text_message(std::string_view role, std::string_view text) const override {
        return {{"role", role == "assistant" ? "model" : "user"}, {"parts", Json::array({{{"text", text}}})}};
    }

    Json user_message(std::string_view text, const std::vector<Attachment>& attachments) const override {
        if (attachments.empty()) return text_message("user", text);
        Json parts = Json::array({{{"text", text}}});
        for (const auto& item : attachments) {
            parts.push_back({{"inlineData", {{"mimeType", item.mime_type}, {"data", item.base64_data}}}});
        }
        return {{"role", "user"}, {"parts", std::move(parts)}};
    }

    Json& message_text(Json& message) const override {
        return message.at("parts").at(0).at("text");
    }

    Json project_prefix(const Turn& turn) const override {
        auto text = format_project_guidance(turn);
        return text.empty() ? Json(nullptr) : Json(std::move(text));
    }

    Json parse_replay(std::string_view raw) const override {
        auto parsed = Json::parse(raw);
        if (parsed.empty() || !parsed.is_object())
            throw std::runtime_error("Missing model replay data");
        return parsed;
    }

    void append_replay(Json& input, const Json& replay) const override {
        input.push_back(replay);
    }

    void append_step_results(Json& input, const Json& replay, const Step& step,
                             const std::map<std::string, std::string>& excerpts,
                             const std::set<std::string_view>& pinned, bool is_last,
                             std::size_t min_excerpt_bytes,
                             std::vector<ExcerptCandidate>& candidates) const override {
        auto blocks = Json::array();
        std::size_t part = 0;
        for (const auto& result : step.results) {
            const auto it = excerpts.find(result.call_id);
            if (it == excerpts.end() && !is_last && !pinned.contains(result.call_id) &&
                result.output.size() > min_excerpt_bytes)
                candidates.push_back({input.size(), blocks.size(), result.call_id});
            const auto output = it != excerpts.end() ? it->second : result.output;
            blocks.push_back(gemini_result(replay, part, result, output));
        }
        if (!step.notice.empty()) blocks.push_back({{"text", step.notice}});
        input.push_back({{"role", "user"}, {"parts", std::move(blocks)}});
    }

    Json& result_text(Json& item, std::size_t block) const override {
        auto& response = item.at("parts").at(block).at("functionResponse").at("response");
        return response.at(response.contains("error") ? "error" : "output");
    }

    Json& output_limit_field(Json& body) const override {
        return body["generationConfig"][max_tokens_field()];
    }

    bool allows_prefix_change(const std::string& key, const Json& previous, const Json& next,
                              bool next_present, bool answer_only) const override {
        // Allow maxOutputTokens updates while keeping other generationConfig fields (e.g. thinkingConfig) identical.
        // 允许仅修改 maxOutputTokens，其他 generationConfig 字段（如 thinkingConfig）必须保持一致。
        if (key == "generationConfig" && next_present && previous.is_object() && next.is_object() &&
            previous.contains("maxOutputTokens") && next.contains("maxOutputTokens") &&
            previous.size() == next.size()) {
            bool only_output = true;
            for (const auto& [field, value] : previous.items()) {
                if (field == "maxOutputTokens") continue;
                const auto it = next.find(field);
                if (it == next.end() || *it != value) {
                    only_output = false;
                    break;
                }
            }
            if (only_output) return true;
        }
        return WireCodec::allows_prefix_change(key, previous, next, next_present, answer_only);
    }

    bool allows_extra_prefix_key(const std::string& key, bool answer_only) const override {
        return (answer_only && key == "toolConfig") || WireCodec::allows_extra_prefix_key(key, answer_only);
    }

    bool finalize_messages(Json& input, const Json&) const override {
        return normalize_adjacent_messages(input, *this);
    }
};

} // namespace（匿名命名空间）

const WireCodec& gemini_wire_codec() {
    static const GeminiCodec codec;
    return codec;
}

} // namespace mint（命名空间结束）
