#include "anthropic/anthropic_codec.h"

#include <nlohmann/json.hpp>

namespace mint {
namespace {
using Json = nlohmann::json;

class AnthropicCodec final : public WireCodec {
public:
    Api api() const noexcept override { return Api::Messages; }
    bool needs_candidate_finalize() const noexcept override { return true; }

    Json project_prefix(const Turn& turn) const override {
        return block_project_prefix(turn, "text");
    }

    Json user_message(std::string_view text, const std::vector<Attachment>& attachments) const override {
        if (attachments.empty()) return text_message("user", text);
        Json blocks = Json::array({{{"type", "text"}, {"text", text}}});
        for (const auto& item : attachments) {
            const char* block_type = item.mime_type == "application/pdf" ? "document" : "image";
            blocks.push_back({{"type", block_type},
                              {"source", {{"type", "base64"},
                                          {"media_type", item.mime_type},
                                          {"data", item.base64_data}}}});
        }
        return {{"role", "user"}, {"content", std::move(blocks)}};
    }

    void append_replay(Json& input, const Json& replay) const override {
        input.push_back({{"role", "assistant"}, {"content", replay}});
    }

    void append_step_results(Json& input, const Json&, const Step& step,
                             const std::map<std::string, std::string>& excerpts,
                             const std::set<std::string_view>& pinned, bool is_last,
                             std::size_t min_excerpt_bytes,
                             std::vector<ExcerptCandidate>& candidates) const override {
        // Messages requires a single user reply with all tool results before any text.
        // Messages 要求在同一条用户消息中先放置所有工具结果，再附加文本。
        auto blocks = Json::array();
        for (const auto& result : step.results) {
            const auto it = excerpts.find(result.call_id);
            if (it == excerpts.end() && !is_last && !pinned.contains(result.call_id) &&
                result.output.size() > min_excerpt_bytes)
                candidates.push_back({input.size(), blocks.size(), result.call_id});
            const auto output = it != excerpts.end() ? it->second : result.output;
            blocks.push_back({{"type", "tool_result"}, {"tool_use_id", result.call_id},
                              {"content", output}, {"is_error", result.failed}});
        }
        if (!step.notice.empty()) blocks.push_back({{"type", "text"}, {"text", step.notice}});
        input.push_back({{"role", "user"}, {"content", std::move(blocks)}});
    }

    Json& result_text(Json& item, std::size_t block) const override {
        return item["content"][block]["content"];
    }

    void adjust_output_limit(Json& body, std::uint64_t cap) const override {
        // Keep Anthropic's thinking budget strictly below max_tokens when the budget narrows output.
        // 当剩余预算调低 max_tokens 时，确保 Anthropic thinking.budget_tokens 严格小于 max_tokens。
        const auto it = body.find("thinking");
        if (it == body.end() || !it->is_object()) return;
        if (it->value("type", std::string{}) != "enabled") return;
        const auto budget = it->value("budget_tokens", std::uint64_t{0});
        if (cap <= 1024) {
            body.erase(it);
        } else if (budget >= cap) {
            (*it)["budget_tokens"] = cap - 1;
        }
    }

    bool finalize_messages(Json& input, const Json&) const override {
        // Rely on top-level automatic cache_control without mutating historical messages between steps.
        // 依赖顶层自动 cache_control，避免在步骤间改写历史消息结构而破坏前缀匹配。
        return normalize_adjacent_messages(input, *this);
    }
};

} // namespace（匿名命名空间）

const WireCodec& anthropic_wire_codec() {
    static const AnthropicCodec codec;
    return codec;
}

} // namespace mint（命名空间结束）
