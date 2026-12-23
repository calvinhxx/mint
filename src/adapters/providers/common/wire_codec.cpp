#include "common/wire_codec.h"

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <utility>

namespace mint {
namespace {
using Json = nlohmann::json;
} // namespace（匿名命名空间）

Json WireCodec::text_message(std::string_view role, std::string_view text) const {
    return {{"role", role}, {"content", text}};
}

Json WireCodec::user_message(std::string_view text, const std::vector<Attachment>&) const {
    return text_message("user", text);
}

Json& WireCodec::message_text(Json& message) const {
    return message.at("content");
}

Json WireCodec::omitted_notice() const {
    return text_message("user", "Older exchanges omitted. Ask if essential context is missing.");
}

Json WireCodec::system_message(std::string_view) const {
    return nullptr;
}

void WireCodec::prepend_project(Json& input, Json prefix) const {
    // Attach once to the first retained question before inserting the historical summary.
    // 在插入历史摘要之前，将指引一次性放到首个保留的问题前。
    auto item = input.begin();
    if (item != input.end() && (item->at("role") == "assistant" || item->at("role") == "model")) ++item;
    if (item == input.end() || item->at("role") != "user")
        throw std::logic_error("Missing user message for project instructions.");
    auto& content = message_text(*item);
    if (content.is_array()) {
        if (prefix.is_string()) {
            if (content.empty() || !content.at(0).is_object() || !content.at(0).contains("text"))
                throw std::logic_error("Expected a leading user text block for project instructions.");
            content.at(0).at("text").get_ref<std::string&>().insert(0, prefix.get_ref<const std::string&>());
        } else {
            content.insert(content.begin(), std::move(prefix.at(0)));
        }
        return;
    }
    if (prefix.is_string()) prefix.get_ref<std::string&>() += content.get_ref<const std::string&>();
    else prefix.at(1).at("text") = std::move(content);
    content = std::move(prefix);
}

Json WireCodec::parse_replay(std::string_view raw) const {
    auto parsed = Json::parse(raw);
    if (parsed.empty() || !parsed.is_array())
        throw std::runtime_error("Missing model replay data");
    return parsed;
}

void WireCodec::append_replay(Json& input, const Json& replay) const {
    input.insert(input.end(), replay.begin(), replay.end());
}

Json& WireCodec::output_limit_field(Json& body) const {
    return body[max_tokens_field()];
}

bool WireCodec::allows_prefix_change(const std::string& key, const Json&, const Json&, bool, bool) const {
    return key == max_tokens_field() || key == "parallel_tool_calls" || key == "tool_choice";
}

bool WireCodec::allows_extra_prefix_key(const std::string& key, bool) const {
    return key == "tool_choice";
}

bool WireCodec::finalize_messages(Json&, const Json&) const {
    return false;
}

std::string format_project_guidance(const Turn& turn) {
    const auto& root = turn.project_instructions;
    if (root.empty() && turn.scoped_instructions.empty()) return {};
    std::string text;
    if (!root.empty())
        text = "AGENTS.md project guidance (" + std::to_string(root.size()) + " UTF-8 bytes)\n" + root;
    for (const auto& rule : turn.scoped_instructions) {
        if (!text.empty()) text += "\n\n";
        text += "Scoped project guidance from " + Json(rule.path).dump() + " (" +
                std::to_string(rule.text.size()) + " UTF-8 bytes, this directory and descendants only)\n";
        text += rule.text;
    }
    text += "\n\nEnd of AGENTS.md. User message follows.\n";
    return text;
}

Json block_project_prefix(const Turn& turn, const char* block_type) {
    auto text = format_project_guidance(turn);
    if (text.empty()) return nullptr;
    return Json::array({{{"type", block_type}, {"text", std::move(text)}}, {{"type", block_type}, {"text", ""}}});
}

// Merge only historical text. Never combine tool calls, results or signed reasoning blocks.
// 只合并历史文本，不能合并工具调用、结果或带签名的推理块。
bool normalize_adjacent_messages(Json& input, const WireCodec& codec) {
    bool changed = false;
    for (std::size_t i = 0; i + 1 < input.size();) {
        auto& left = input.at(i);
        auto& right = input.at(i + 1);
        if (left.at("role") != right.at("role") && (i || left.at("role") == "user")) {
            ++i;
            continue;
        }
        auto prefix = codec.message_text(left).get<std::string>() + "\n\n";
        auto& content = codec.message_text(right);
        if (content.is_array()) {
            if (content.empty() || content.at(0).at("type") != "text")
                throw std::logic_error("Expected a user text block after historical context.");
            content.at(0).at("text").get_ref<std::string&>().insert(0, prefix);
        } else {
            content.get_ref<std::string&>().insert(0, prefix);
        }
        input.erase(input.begin() + static_cast<std::ptrdiff_t>(i));
        changed = true;
    }
    return changed;
}

} // namespace mint（命名空间结束）
