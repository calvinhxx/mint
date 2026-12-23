#include "openai/responses_codec.h"

#include <nlohmann/json.hpp>

namespace mint {
namespace {
using Json = nlohmann::json;

class ResponsesCodec final : public WireCodec {
public:
    explicit ResponsesCodec(Api api) : api_(api) {}

    Api api() const noexcept override { return api_; }

    Json user_message(std::string_view text, const std::vector<Attachment>& attachments) const override {
        if (attachments.empty()) return text_message("user", text);
        Json blocks = Json::array({{{"type", "input_text"}, {"text", text}}});
        for (const auto& item : attachments) {
            const auto data_url = "data:" + item.mime_type + ";base64," + item.base64_data;
            if (item.mime_type == "application/pdf") {
                blocks.push_back({{"type", "input_file"}, {"filename", item.filename}, {"file_data", data_url}});
            } else {
                blocks.push_back({{"type", "input_image"}, {"image_url", data_url}});
            }
        }
        return {{"role", "user"}, {"content", std::move(blocks)}};
    }

    Json omitted_notice() const override {
        return text_message(api_ == Api::Responses ? "developer" : "user",
                            "Older exchanges omitted. Ask if essential context is missing.");
    }

    Json project_prefix(const Turn& turn) const override {
        if (api_ == Api::CompatibleResponses) {
            auto text = format_project_guidance(turn);
            return text.empty() ? Json(nullptr) : Json(std::move(text));
        }
        return block_project_prefix(turn, "input_text");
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
            input.push_back({{"type", "function_call_output"}, {"call_id", result.call_id}, {"output", output}});
        }
        if (!step.notice.empty()) input.push_back({{"role", "user"}, {"content", step.notice}});
    }

    Json& result_text(Json& item, std::size_t) const override {
        return item["output"];
    }

    bool allows_prefix_change(const std::string& key, const Json& previous, const Json& next,
                              bool next_present, bool answer_only) const override {
        // Answer-only gateways omit tools. Never deduct their old bytes from the new suffix.
        // 兼容网关仅作答时会省略工具。不可用旧工具的字节数抵扣新增内容。
        if (api_ == Api::CompatibleResponses && answer_only && key == "tools" && !next_present) return true;
        return WireCodec::allows_prefix_change(key, previous, next, next_present, answer_only);
    }

private:
    Api api_;
};

} // namespace（匿名命名空间）

const WireCodec& responses_wire_codec(Api api) {
    static const ResponsesCodec native(Api::Responses);
    static const ResponsesCodec compatible(Api::CompatibleResponses);
    return api == Api::CompatibleResponses ? compatible : native;
}

} // namespace mint（命名空间结束）
