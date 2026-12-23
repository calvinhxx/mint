#include "openai_chat/chat_codec.h"

#include <nlohmann/json.hpp>

namespace mint {
namespace {
using Json = nlohmann::json;

bool uses_max_completion_tokens(std::string_view model) noexcept {
    return model == "o1" || model.starts_with("o1-") ||
           model == "o3" || model.starts_with("o3-") ||
           model == "o4" || model.starts_with("o4-") ||
           model == "gpt-5" || model.starts_with("gpt-5-") || model.starts_with("gpt-5.");
}

class ChatCodec final : public WireCodec {
public:
    Api api() const noexcept override { return Api::ChatCompletions; }
    bool needs_candidate_finalize() const noexcept override { return true; }

    Json system_message(std::string_view instructions) const override {
        return {{"role", "system"}, {"content", instructions}};
    }

    Json user_message(std::string_view text, const std::vector<Attachment>& attachments) const override {
        if (attachments.empty()) return text_message("user", text);
        Json blocks = Json::array({{{"type", "text"}, {"text", text}}});
        for (const auto& item : attachments) {
            const auto data_url = "data:" + item.mime_type + ";base64," + item.base64_data;
            if (item.mime_type == "application/pdf") {
                blocks.push_back({{"type", "file"},
                                  {"file", {{"filename", item.filename}, {"file_data", data_url}}}});
            } else {
                blocks.push_back({{"type", "image_url"}, {"image_url", {{"url", data_url}}}});
            }
        }
        return {{"role", "user"}, {"content", std::move(blocks)}};
    }

    Json project_prefix(const Turn& turn) const override {
        auto text = format_project_guidance(turn);
        return text.empty() ? Json(nullptr) : Json(std::move(text));
    }

    void append_step_results(Json& input, const Json&, const Step& step,
                             const std::map<std::string, std::string>& excerpts,
                             const std::set<std::string_view>& pinned, bool is_last,
                             std::size_t min_excerpt_bytes,
                             std::vector<ExcerptCandidate>& candidates) const override {
        for (const auto& result : step.results) {
            const auto it = excerpts.find(result.call_id);
            if (it == excerpts.end() && !is_last && !pinned.contains(result.call_id) &&
                result.output.size() > min_excerpt_bytes)
                candidates.push_back({input.size(), 0, result.call_id});
            const auto output = it != excerpts.end() ? it->second :
                result.failed ? "Tool error: " + result.output : result.output;
            input.push_back({{"role", "tool"}, {"tool_call_id", result.call_id}, {"content", output}});
        }
        if (!step.notice.empty()) input.push_back({{"role", "user"}, {"content", step.notice}});
    }

    Json& result_text(Json& item, std::size_t) const override {
        return item["content"];
    }

    Json& output_limit_field(Json& body) const override {
        if (const auto model = body.find("model");
            model != body.end() && model->is_string() &&
            uses_max_completion_tokens(model->get_ref<const std::string&>())) {
            return body["max_completion_tokens"];
        }
        return body[max_tokens_field()];
    }

    bool allows_prefix_change(const std::string& key, const Json& previous, const Json& next,
                              bool next_present, bool answer_only) const override {
        if (answer_only && key == "tools" && !next_present) return true;
        if (key == "max_completion_tokens") return true;
        return WireCodec::allows_prefix_change(key, previous, next, next_present, answer_only);
    }

    bool finalize_messages(Json& input, const Json& system_msg) const override {
        input.insert(input.begin(), system_msg);
        return true;
    }
};

} // namespace（匿名命名空间）

const WireCodec& chat_wire_codec() {
    static const ChatCodec codec;
    return codec;
}

} // namespace mint（命名空间结束）
