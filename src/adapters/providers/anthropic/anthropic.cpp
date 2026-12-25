#include "anthropic/anthropic.h"
#include "anthropic/anthropic_stream.h"
#include "common/tool_json.h"
#include "common/usage.h"

#include <algorithm>
#include <optional>
#include <stdexcept>

namespace mint {
namespace {

using Json = nlohmann::json;

Json request_settings(const Turn& turn, const ModelProfile& profile, std::uint64_t output_limit) {
    const auto& model = profile.model;
    if (turn.summarizing) return {{"model", model}, {"system", turn.instructions}};
    auto tools = Json::array();
    for (const auto& tool : turn.tools) {
        tools.push_back({{"name", tool.name}, {"description", tool.description},
                         {"input_schema", tool_schema(tool, false)}});
    }
    // Pin explicit ephemeral cache breakpoints on the system block and final tool definition.
    // 在 system 块和最后一个工具定义上放置显式 ephemeral 缓存断点。
    if (!tools.empty()) {
        tools.back()["cache_control"] = {{"type", "ephemeral"}};
    }
    Json system = Json::array({{{"type", "text"},
                                {"text", turn.instructions},
                                {"cache_control", {{"type", "ephemeral"}}}}});
    // Pin explicit ephemeral breakpoints on system/tools plus top-level automatic caching (3 <= 4 limit).
    // 在 system、最后一个工具及顶层设置 ephemeral 缓存断点（共 3 个，不超过 Anthropic 的 4 个上限）。
    Json body{
        {"model", model}, {"system", std::move(system)},
        {"tools", std::move(tools)},
        {"cache_control", {{"type", "ephemeral"}}}
    };
    if (turn.answer_only) body["tool_choice"] = {{"type", "none"}};
    if (!turn.subagent && !turn.output_schema_json.empty()) {
        const auto schema = Json::parse(turn.output_schema_json);
        body["output_config"] = {{"format", {{"type", "json_schema"}, {"schema", schema}}}};
    }
    if (turn.reasoning_effort == ReasoningEffort::Default) return body;
    if (turn.reasoning_effort == ReasoningEffort::Off) {
        body["thinking"] = {{"type", "disabled"}};
    } else if (profile.reasoning_profile.control == ReasoningControl::Adaptive) {
        // Preserve the output schema alongside effort. Adaptive thinking takes no token budget.
        // 同时保留输出结构与推理强度。自适应思考不使用 token 预算。
        body["thinking"] = {{"type", "adaptive"}};
        body["output_config"]["effort"] = reasoning_effort_name(turn.reasoning_effort);
    } else {
        std::uint64_t desired;
        switch (turn.reasoning_effort) {
        case ReasoningEffort::Low: desired = 1024; break;
        case ReasoningEffort::Medium: desired = 4096; break;
        case ReasoningEffort::High: desired = 10240; break;
        default: throw std::runtime_error("Unsupported Messages thinking budget.");
        }
        // The model window may cap max_tokens before the remaining turn budget is applied.
        // 剩余轮次预算生效前，模型窗口可能已降低 max_tokens 上限。
        const auto max_output = context_policy(profile.window, output_limit).reserve;
        if (max_output > 1024) {
            const std::uint64_t ceiling = max_output > 2048 ? max_output - 1024 : 1024;
            const std::uint64_t budget_tokens = std::min(desired, ceiling);
            body["thinking"] = {{"type", "enabled"}, {"budget_tokens", budget_tokens}};
        }
    }
    return body;
}

void account_usage(const Json& response, TurnBudget& budget, bool complete, bool caching) {
    const auto usage = response.find("usage");
    if (usage == response.end() || !usage->is_object()) return;
    const auto output = token_count(*usage, "output_tokens");
    bool invalid = false;
    // Cap each addend just above the ledger ceiling. Even an enormous counter must trip the limit.
    // 每个加数截断到略高于账本上限的值。即使计数极大，也必须触发超限检查。
    const auto count = [&](const Json& object, const char* key, bool nullable = false) -> std::optional<std::uint64_t> {
        const auto it = object.find(key);
        if (it == object.end() || (nullable && it->is_null())) return {};
        const auto value = token_count(object, key);
        if (value) return std::min(*value, std::uint64_t{1'000'000'001});
        invalid = true;
        return {};
    };
    const auto input = count(*usage, "input_tokens");
    const auto read = count(*usage, "cache_read_input_tokens", true);
    auto written = count(*usage, "cache_creation_input_tokens", true);
    std::uint64_t detail = 0;
    if (auto creation = usage->find("cache_creation"); creation != usage->end() && !creation->is_null()) {
        const auto short_lived = count(*creation, "ephemeral_5m_input_tokens");
        const auto long_lived = count(*creation, "ephemeral_1h_input_tokens");
        detail = short_lived.value_or(0) + long_lived.value_or(0);
        // Only five-minute writes were requested. Missing zero details are harmless when totals agree.
        // 只请求了五分钟缓存写入。合计一致时允许省略值为零的明细。
        if (!creation->is_object() || long_lived.value_or(0) ||
            (written && short_lived && *written != *short_lived)) invalid = true;
        if (!written && short_lived && !long_lived.value_or(0)) written = short_lived;
    }
    const auto total = input.value_or(0) + read.value_or(0) + std::max(detail, written.value_or(0));
    if (!complete || invalid || !output || !*output)
        return budget.check_partial_usage(total, output.value_or(0));
    // Uncached maintenance requests need no cache breakdown unless the server reports cache activity.
    // 未请求缓存的维护请求无需缓存明细，除非服务端报告了实际缓存用量。
    if (!caching && input && !read.value_or(0) && !written.value_or(0) && !detail)
        return budget.settle({*input, 0, *output, 0}, true);
    // Missing input components leave a lower bound. Only the final output count is confirmed.
    // 输入分项缺失时仅能确定下界。此时只结算已确认的最终输出量。
    if (!input || !read || !written) return budget.settle_output(total, *output);
    budget.settle({total, *read, *output, *written}, true);
}

std::string string_or(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

ModelReply parse_response(const Json& message) {
    if (string_or(message, "type") != "message" || string_or(message, "role") != "assistant" ||
        !message.at("content").is_array())
        throw std::runtime_error("Invalid Messages API response");
    const auto& stop = message.at("stop_reason");
    if (stop == "max_tokens") throw std::runtime_error("Messages API reached its output limit.");
    if (stop != "tool_use" && stop != "end_turn" && stop != "stop_sequence" && stop != "refusal")
        throw std::runtime_error("Incomplete Messages API response");

    const auto& content = message.at("content");
    ModelReply reply;
    for (const auto& block : content) {
        const auto& type = block.at("type");
        if (type == "text") {
            if (!reply.text.empty()) reply.text += '\n';
            reply.text += block.at("text").get_ref<const std::string&>();
        } else if (type == "tool_use") {
            reply.calls.push_back({block.at("id").get<std::string>(), block.at("name").get<std::string>(),
                                   decode_arguments(block.at("input"))});
        } else if (type != "thinking" && type != "redacted_thinking") {
            throw std::runtime_error("Unsupported Messages API content block");
        }
    }
    if ((stop == "tool_use") != !reply.calls.empty())
        throw std::runtime_error("Inconsistent Messages API tool response");
    reply.refused = stop == "refusal";
    if (reply.refused && reply.text.find_first_not_of(" \t\r\n") == reply.text.npos)
        reply.text = "The model declined this request.";
    // Preserve the entire assistant block list, including opaque signatures, only for this tool round.
    // 仅在本轮工具回放中完整保留助手内容块及其不透明签名。
    if (!reply.calls.empty()) reply.replay = content.dump();
    return reply;
}

} // namespace（匿名命名空间）

ModelReply AnthropicMessages::infer(const Turn& turn, TurnBudget& budget, std::size_t context_target) try {
    std::optional<AnthropicStream> stream;
    stream.emplace(turn);
    Json message;
    try {
        const auto reply = exchange(turn, budget, context_target, request_settings(turn, profile(), budget.output_limit()),
                                    [&](std::string_view data) {
            stream->receive(data);
            return stream->complete();
        },
        [&] { return !stream->has_output(); },
        [&] { stream.emplace(turn); });
        message = reply.event_stream ? stream->finish() : Json::parse(reply.body);
    } catch (...) {
        // A broken stream can prove an overrun but cannot release a reservation.
        // 中断的流可以证明已经超限，但不能释放预留。
        if (stream) account_usage(stream->partial_message(), budget, false, !turn.summarizing);
        throw;
    }
    account_usage(message, budget, true, !turn.summarizing);
    return parse_response(message);
} catch (const Json::exception&) {
    throw std::runtime_error("Invalid JSON in Messages API exchange");
}

} // namespace mint（命名空间结束）
