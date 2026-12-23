#pragma once

#include "core/model.h"

#include <nlohmann/json.hpp>

namespace mint {

// Assemble one assistant message before validating any executable tool calls.
// 先组装一条完整的助手消息，再校验其中可执行的工具调用。
class ChatStream {
    using Json = nlohmann::json;
public:
    explicit ChatStream(const Turn& turn) : turn_(turn) {}
    void receive(std::string_view data);
    Json finish();
    bool complete() const { return done_; }
    bool has_usage() const { return !usage_.is_null(); }
    bool final_usage() const { return final_usage_ && consistent_usage_; }
    bool has_output() const { return saw_output_; }
    Json partial_response() const { return {{"usage", usage_}}; }

private:
    enum class PreviewKind { None, Content, Refusal };

    struct ToolCallAccum {
        bool seen = false;
        std::string id;
        std::string name;
        std::string arguments;
    };

    void append_text(const Json& delta, const char* key, std::string& target, PreviewKind kind);
    void append_tool_call(const Json& item);

    const Turn& turn_;
    bool done_ = false;
    bool final_usage_ = false;
    bool consistent_usage_ = true;
    bool has_content_ = false;
    bool saw_output_ = false;
    PreviewKind last_preview_ = PreviewKind::None;
    std::string finish_reason_;
    std::string content_;
    std::string refusal_;
    std::string reasoning_;
    std::vector<ToolCallAccum> tool_calls_;
    Json usage_;
};

} // namespace mint（命名空间结束）
