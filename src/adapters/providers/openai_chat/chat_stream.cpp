#include "chat_stream.h"
#include "core/cancellation.h"
#include "inference/provider.h"

#include <stdexcept>
#include <utility>

namespace mint {
namespace {

void merge_identifier(const nlohmann::json& object, const char* key, std::string& target) {
    const auto part = object.find(key);
    if (part == object.end() || part->is_null()) return;
    if (!part->is_string()) throw std::runtime_error("Malformed Chat Completions stream tool call");
    const auto& value = part->get_ref<const std::string&>();
    if (target.empty()) target = value;
    else if (!value.empty() && target != value)
        throw std::runtime_error("Malformed Chat Completions stream tool call");
}

// Retain peak counts as lower bounds. A merged or decreasing report cannot settle a hold.
// 只将先前较大的计数作为用量证据。合并补齐或回退的计数不能用于结算。
bool retain_usage(nlohmann::json& next, const nlohmann::json& previous) {
    if (!next.is_object()) {
        next = previous;
        return false;
    }
    bool consistent = true;
    const auto retain = [&](auto& target, const auto& source, const char* key) {
        const auto value = target.find(key);
        const auto prior = source.find(key);
        if (value != target.end() && !value->is_number_unsigned()) consistent = false;
        if (prior != source.end() && prior->is_number_unsigned() &&
            (value == target.end() || !value->is_number_unsigned() || *value < *prior)) {
            target[key] = *prior;
            consistent = false;
        }
    };
    for (const auto* key : {"prompt_tokens", "completion_tokens", "total_tokens"})
        retain(next, previous, key);
    const auto details = [&](const char* group, const char* key) {
        const auto prior = previous.find(group);
        const auto detail = next.find(group);
        if (detail != next.end() && !detail->is_null()) {
            if (!detail->is_object() || (detail->contains(key) && !detail->at(key).is_number_unsigned()))
                consistent = false;
        }
        if (prior == previous.end() || !prior->contains(key)) return;
        auto& target = next[group];
        if (!target.is_object()) target = nlohmann::json::object();
        retain(target, *prior, key);
    };
    details("prompt_tokens_details", "cached_tokens");
    details("completion_tokens_details", "reasoning_tokens");
    return consistent;
}

} // namespace（匿名命名空间）

void ChatStream::receive(std::string_view data) {
    check_cancelled(turn_.cancelled);
    if (data.empty()) return;
    if (done_) throw std::runtime_error("Unexpected event after Chat Completions stream completion");
    if (data == "[DONE]") {
        done_ = true;
        return;
    }
    auto event = Json::parse(data);
    if (!event.is_object()) throw std::runtime_error("Malformed Chat Completions stream event");
    const auto usage = event.find("usage");
    const bool updated = usage != event.end() && !usage->is_null();
    if (updated) {
        if (!retain_usage(*usage, usage_)) consistent_usage_ = false;
        usage_ = std::move(*usage);
        final_usage_ = !finish_reason_.empty();
    }
    if (const auto err_it = event.find("error"); err_it != event.end() && !err_it->is_null()) {
        bool transient = false;
        if (err_it->is_object()) {
            for (const char* key : {"type", "code"}) {
                const auto it = err_it->find(key);
                if (it != err_it->end() && it->is_string()) {
                    const auto& value = it->get_ref<const std::string&>();
                    if (value == "rate_limit_exceeded" || value == "server_error" ||
                        value == "overloaded" || value == "overloaded_error" ||
                        value == "rate_limit_error")
                        transient = true;
                }
            }
        }
        if (transient) throw ProviderUnavailable("Chat Completions stream reported an error");
        throw std::runtime_error("Chat Completions stream reported an error");
    }
    const auto choices_it = event.find("choices");
    if (choices_it == event.end() || choices_it->is_null()) return;
    if (!choices_it->is_array()) throw std::runtime_error("Malformed Chat Completions stream event");
    if (choices_it->empty()) return;
    const auto& choice = choices_it->at(0);
    if (!choice.is_object()) throw std::runtime_error("Malformed Chat Completions stream event");
    if (const auto finish_it = choice.find("finish_reason");
        finish_it != choice.end() && !finish_it->is_null()) {
        if (!finish_it->is_string()) throw std::runtime_error("Malformed Chat Completions stream event");
        const auto& next = finish_it->get_ref<const std::string&>();
        if (!finish_reason_.empty() && finish_reason_ != next)
            throw std::runtime_error("Malformed Chat Completions stream event");
        finish_reason_ = next;
        if (updated) final_usage_ = !finish_reason_.empty();
    }
    const auto delta_it = choice.find("delta");
    if (delta_it == choice.end() || delta_it->is_null()) return;
    if (!delta_it->is_object()) throw std::runtime_error("Malformed Chat Completions stream event");
    const auto& delta = *delta_it;
    if (const auto role_it = delta.find("role"); role_it != delta.end() && !role_it->is_null()) {
        if (!role_it->is_string() || *role_it != "assistant")
            throw std::runtime_error("Malformed Chat Completions stream event");
    }
    append_text(delta, "content", content_, PreviewKind::Content);
    append_text(delta, "refusal", refusal_, PreviewKind::Refusal);
    // Never stream opaque reasoning text to the user. Keep it only for tool-round replay.
    // 禁止向用户流式输出推理文本，仅在工具回放时保留。
    append_text(delta, "reasoning_content", reasoning_, PreviewKind::None);
    if (const auto calls_it = delta.find("tool_calls"); calls_it != delta.end() && !calls_it->is_null()) {
        if (!calls_it->is_array()) throw std::runtime_error("Malformed Chat Completions stream event");
        for (const auto& item : *calls_it) append_tool_call(item);
    }
}

nlohmann::json ChatStream::finish() {
    check_cancelled(turn_.cancelled);
    if (!done_ || finish_reason_.empty())
        throw std::runtime_error("Chat Completions stream ended before completion");
    auto calls = Json::array();
    for (const auto& slot : tool_calls_) {
        if (!slot.seen) throw std::runtime_error("Malformed Chat Completions stream tool call index");
        calls.push_back({{"id", slot.id},
                         {"type", "function"},
                         {"function", {{"name", slot.name}, {"arguments", slot.arguments}}}});
    }
    Json message{{"role", "assistant"}};
    if (has_content_) message["content"] = content_;
    else if (!calls.empty()) message["content"] = nullptr;
    if (!refusal_.empty()) message["refusal"] = refusal_;
    if (!reasoning_.empty()) message["reasoning_content"] = reasoning_;
    if (!calls.empty()) message["tool_calls"] = std::move(calls);
    Json response{{"choices", Json::array({{{"finish_reason", finish_reason_},
                                            {"message", std::move(message)}}})}};
    if (has_usage()) response["usage"] = usage_;
    return response;
}

void ChatStream::append_text(const Json& delta, const char* key, std::string& target, PreviewKind kind) {
    const auto it = delta.find(key);
    if (it == delta.end() || it->is_null()) return;
    if (!it->is_string()) throw std::runtime_error("Malformed Chat Completions stream event");
    const auto& chunk = it->get_ref<const std::string&>();
    if (kind == PreviewKind::Content) has_content_ = true;
    if (chunk.empty()) return;
    saw_output_ = true;
    target += chunk;
    if (kind == PreviewKind::None) {
        if (turn_.thinking_delta) turn_.thinking_delta(chunk);
        return;
    }
    if (!turn_.text_delta) return;
    if (last_preview_ != PreviewKind::None && last_preview_ != kind) turn_.text_delta("\n");
    last_preview_ = kind;
    turn_.text_delta(chunk);
}

void ChatStream::append_tool_call(const Json& item) {
    if (!item.is_object()) throw std::runtime_error("Malformed Chat Completions stream tool call");
    const auto index_it = item.find("index");
    if (index_it == item.end() || !index_it->is_number_unsigned())
        throw std::runtime_error("Malformed Chat Completions stream tool call index");
    const auto index = index_it->get<std::size_t>();
    constexpr std::size_t max_stream_tool_calls = 128;
    if (index >= max_stream_tool_calls)
        throw std::runtime_error("Chat Completions stream exceeded tool call limit");
    if (const auto type_it = item.find("type");
        type_it != item.end() && !type_it->is_null() && *type_it != "function")
        throw std::runtime_error("Unsupported Chat Completions API tool call type");
    if (index >= tool_calls_.size()) tool_calls_.resize(index + 1);
    auto& slot = tool_calls_[index];
    slot.seen = true;
    saw_output_ = true;
    merge_identifier(item, "id", slot.id);
    if (const auto fn_it = item.find("function"); fn_it != item.end() && !fn_it->is_null()) {
        if (!fn_it->is_object()) throw std::runtime_error("Malformed Chat Completions stream tool call");
        merge_identifier(*fn_it, "name", slot.name);
        if (const auto args_it = fn_it->find("arguments"); args_it != fn_it->end() && !args_it->is_null()) {
            if (!args_it->is_string()) throw std::runtime_error("Malformed Chat Completions stream tool call");
            slot.arguments += args_it->get_ref<const std::string&>();
        }
    }
}

} // namespace mint（命名空间结束）
