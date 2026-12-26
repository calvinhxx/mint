#include "anthropic/anthropic_stream.h"
#include "core/cancellation.h"
#include "inference/provider.h"

#include <initializer_list>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

using Json = nlohmann::json;

[[noreturn]] void malformed() {
    throw std::runtime_error("Malformed Anthropic stream event");
}

const std::string& field(const Json& object, const char* name) {
    return object.at(name).get_ref<const std::string&>();
}

bool merge_counters(Json& usage, const Json& update, std::initializer_list<const char*> keys) {
    if (!update.is_object()) malformed();
    bool valid = usage.is_object();
    if (!valid) usage = Json::object();
    // Keep each high-water mark before rejecting a bad delta. Sibling counters may prove an overrun.
    // 拒绝异常增量前先保留各项最高计数，其他字段可能已证明超限。
    for (const auto* key : keys) {
        const auto next = update.find(key);
        if (next == update.end()) continue;
        // A nullable input delta leaves the previous cumulative count unchanged.
        // 输入增量为空时沿用先前的累计计数。
        const std::string_view name(key);
        if (next->is_null() && (name == "input_tokens" || name == "cache_read_input_tokens" ||
                                name == "cache_creation_input_tokens")) continue;
        const auto previous = usage.find(key);
        if (!next->is_number_unsigned() || (previous != usage.end() &&
            previous->is_number_unsigned() && *next < *previous)) {
            valid = false;
            continue;
        }
        if (previous != usage.end() && !previous->is_number_unsigned() &&
            !(previous->is_null() && (name == "cache_read_input_tokens" || name == "cache_creation_input_tokens")))
            valid = false;
        usage[key] = *next;
    }
    return valid;
}

void merge_usage(Json& usage, const Json& update) {
    bool valid = merge_counters(usage, update, {"input_tokens", "output_tokens", "cache_read_input_tokens",
                                               "cache_creation_input_tokens"});
    // A null breakdown supplies no new counters and must never erase a previous high-water mark.
    // 空明细没有提供新计数，不能清除之前记录的最高值。
    if (auto it = update.find("cache_creation"); it != update.end() && !it->is_null()) {
        auto& details = usage["cache_creation"];
        if (details.is_null()) details = Json::object();
        if (!merge_counters(details, *it, {"ephemeral_5m_input_tokens", "ephemeral_1h_input_tokens"}))
            valid = false;
    }
    if (!valid) throw std::runtime_error("Invalid or decreasing Anthropic usage counter");
}

} // namespace（匿名命名空间）

void AnthropicStream::preview(std::string_view text, bool first) {
    if (text.empty() || !turn_.text_delta) return;
    if (first && previewed_) turn_.text_delta("\n");
    turn_.text_delta(text);
    previewed_ = true;
}

void AnthropicStream::append(const Json& delta) {
    auto& block = message_.at("content").back();
    const auto& kind = field(block, "type");
    const auto& type = field(delta, "type");
    if (kind == "text" && type == "text_delta") {
        auto& text = block.at("text").get_ref<std::string&>();
        const auto& part = field(delta, "text");
        if (!part.empty()) saw_output_ = true;
        preview(part, text.empty());
        text += part;
    } else if (kind == "tool_use" && type == "input_json_delta") {
        if (!block.at("input").empty()) malformed();
        const auto& part = field(delta, "partial_json");
        if (!part.empty()) saw_output_ = true;
        arguments_ += part;
    } else if (kind == "thinking" && (type == "thinking_delta" || type == "signature_delta")) {
        // Keep opaque reasoning blocks for replay and forward thinking deltas only to the dedicated callback.
        // 保留推理块供协议回放，思考增量仅传递给专用回调。
        const auto* key = type == "thinking_delta" ? "thinking" : "signature";
        const auto& part = field(delta, key);
        if (!part.empty()) saw_output_ = true;
        if (!block.contains(key)) block[key] = "";
        block.at(key).get_ref<std::string&>() += part;
        if (type == "thinking_delta" && !part.empty() && turn_.thinking_delta) turn_.thinking_delta(part);
    } else if (kind == "text" && type == "citations_delta") {
        block["citations"].push_back(delta.at("citation"));
    } else {
        malformed();
    }
}

void AnthropicStream::receive(std::string_view data) try {
    check_cancelled(turn_.cancelled);
    if (data.empty()) return;
    auto event = Json::parse(data);
    const auto& type = field(event, "type");
    if (type.empty()) malformed();
    if (type == "ping") return;
    if (type == "error") {
        bool transient = false;
        if (const auto err = event.find("error"); err != event.end() && err->is_object()) {
            if (const auto kind = err->find("type"); kind != err->end() && kind->is_string()) {
                const auto& value = kind->get_ref<const std::string&>();
                transient = value == "overloaded_error" || value == "rate_limit_error";
            }
        }
        if (transient) throw ProviderUnavailable("Anthropic stream reported an error");
        throw std::runtime_error("Anthropic stream reported an error");
    }
    if (type == "message_start") {
        if (phase_ != Phase::Start) malformed();
        message_ = std::move(event.at("message"));
        const auto& content = message_.at("content");
        if (!content.is_array() || !content.empty() ||
            (message_.contains("stop_reason") && !message_.at("stop_reason").is_null())) malformed();
        // The initial output counter is provisional. Final deltas report cumulative usage.
        // 初始输出计数只是预估值，后续消息增量中的用量为累计值。
        if (auto it = message_.find("usage"); it != message_.end() && it->is_object())
            it->erase("output_tokens");
        phase_ = Phase::Content;
    } else if (type == "content_block_start") {
        if (phase_ != Phase::Content) malformed();
        auto& content = message_.at("content");
        const auto& index = event.at("index");
        if (!index.is_number_unsigned() || index != content.size()) malformed();
        auto& block = event.at("content_block");
        const auto& kind = field(block, "type");
        if (kind == "text") {
            const auto& text = field(block, "text");
            if (!text.empty()) saw_output_ = true;
            preview(text, true);
        }
        if (kind == "tool_use") {
            if (!block.at("input").is_object()) malformed();
            saw_output_ = true;
        }
        content.push_back(std::move(block));
        phase_ = Phase::Block;
    } else if (type == "content_block_delta" || type == "content_block_stop") {
        if (phase_ != Phase::Block) malformed();
        auto& content = message_.at("content");
        const auto& index = event.at("index");
        if (!index.is_number_unsigned() || index != content.size() - 1) malformed();
        if (type == "content_block_delta") {
            append(event.at("delta"));
            return;
        }
        // Tool input can split anywhere. Publish no calls until the entire message completes.
        // 工具参数可能在任意位置分片。整条消息完成前不发布任何调用。
        if (!arguments_.empty()) {
            if (arguments_.find_first_not_of(" \t\r\n") != std::string::npos) {
                auto input = Json::parse(arguments_);
                if (!input.is_object()) malformed();
                content.back()["input"] = std::move(input);
            }
            arguments_.clear();
        }
        phase_ = Phase::Content;
    } else if (type == "message_delta") {
        if (phase_ != Phase::Content && phase_ != Phase::Tail) malformed();
        const auto& delta = event.at("delta");
        if (!delta.is_object()) malformed();
        for (const auto* key : {"stop_reason", "stop_sequence"}) {
            if (!delta.contains(key) || delta.at(key).is_null()) continue;
            if (!delta.at(key).is_string() || (message_.contains(key) && !message_.at(key).is_null() &&
                                              message_.at(key) != delta.at(key))) malformed();
            message_[key] = delta.at(key);
        }
        if (event.contains("usage")) {
            if (!message_.contains("usage")) message_["usage"] = Json::object();
            merge_usage(message_.at("usage"), event.at("usage"));
        }
        phase_ = Phase::Tail;
    } else if (type == "message_stop") {
        if (phase_ != Phase::Tail || field(message_, "stop_reason").empty()) malformed();
        phase_ = Phase::Done;
    }
    // Ignore future top-level metadata. Unknown content deltas still invalidate the block.
    // 忽略未来新增的顶层元数据，无法识别的内容增量仍会使当前内容块无效。
} catch (const Json::exception&) {
    // JSON diagnostics may contain tool arguments or private provider content.
    // JSON 诊断可能包含工具参数或不应输出的服务响应内容。
    phase_ = Phase::Failed;
    malformed();
} catch (...) {
    phase_ = Phase::Failed;
    throw;
}

nlohmann::json AnthropicStream::finish() {
    check_cancelled(turn_.cancelled);
    if (!complete() || message_.is_null()) throw std::runtime_error("Anthropic stream ended before completion");
    return std::move(message_);
}

} // namespace mint（命名空间结束）
