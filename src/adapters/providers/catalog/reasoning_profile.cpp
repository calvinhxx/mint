#include "reasoning_profile.h"
#include "model_capabilities.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <initializer_list>

namespace mint {
namespace {
using Json = nlohmann::json;
using Level = ReasoningEffort;
using Control = ReasoningControl;

bool any_of(std::string_view id, std::initializer_list<std::string_view> names) {
    return std::ranges::find(names, id) != names.end();
}

// Match complete model names and verified snapshots. Compatible gateways can reuse arbitrary names.
// 只匹配完整模型名称和已核实的快照。兼容网关可以复用任意模型名称。
ReasoningProfile openai(std::string_view id, Api api) {
    using enum ReasoningEffort;
    if (api == Api::CompatibleResponses) return {};
    if (const auto base = openai_snapshot_base(id); !base.empty()) id = base;
    if (any_of(id, {"gpt-4.1", "gpt-4.1-mini", "gpt-4.1-nano", "gpt-4o", "gpt-4o-mini", "gpt-3.5-turbo"}))
        return {true};
    if (any_of(id, {"gpt-6-luna", "gpt-6-sol"})) {
        // Mint always offers tools. Chat Completions requires reasoning off to call them on these models.
        // Mint 始终提供工具。这些模型通过 Chat Completions 调用工具时要求关闭推理。
        if (api == Api::ChatCompletions) return {true, {Off}};
        return {true, {Off, Low, Medium, High, XHigh, Max}, Medium};
    }
    if (any_of(id, {"gpt-6-astra", "gpt-6.1-sol", "gpt-6.2-astra", "gpt-6.2-sol", "gpt-6.3-astra"})) {
        if (api == Api::ChatCompletions) return {true, {Low, Medium, High, XHigh}, Medium};
        return {true, {Low, Medium, High, XHigh, Max}, Medium};
    }
    if (any_of(id, {"gpt-5.2", "gpt-5.4", "gpt-5.4-mini", "gpt-5.4-nano", "gpt-5.5"}))
        return {true, {Off, Low, Medium, High, XHigh}, id == "gpt-5.5" ? Medium : Off};
    if (id == "gpt-5.1") return {true, {Off, Low, Medium, High}, Off};
    if (id == "gpt-5.2-pro") return {true, {Medium, High, XHigh}};
    if (id == "gpt-5.4-pro") return {true, {Medium, High, XHigh}, Medium};
    if (id == "gpt-5.5-pro") return {true, {Medium, High, XHigh}, High};
    if (any_of(id, {"gpt-5.1-codex-max", "gpt-5.2-codex", "gpt-5.3-codex"}))
        return {true, {Low, Medium, High, XHigh}};
    if (any_of(id, {"gpt-5", "gpt-5-mini", "gpt-5-nano"}))
        return {true, {Minimal, Low, Medium, High}, Medium};
    if (id == "gpt-5-pro") return {true, {High}, High};
    if (any_of(id, {"o1", "o3", "o3-mini", "o4-mini", "gpt-5-codex", "gpt-5.1-codex"}))
        return {true, {Low, Medium, High}, Medium};
    return {};
}

ReasoningProfile gemini(std::string_view id) {
    using enum ReasoningEffort;
    constexpr auto level = Control::ThinkingLevel;
    if (any_of(id, {"gemini-4-neon", "gemini-4-hydrogen"}))
        return {true, {Low, Medium, High, XHigh}, High, level};
    if (id == "gemini-helium") return {true, {Minimal, Low, Medium, High, XHigh}, High, level};
    if (any_of(id, {"gemini-4-carbon", "gemini-3.8-flash"}))
        return {true, {Low, Medium, High}, Medium, level};
    if (id == "gemini-3.6-flash") return {true, {Minimal, Low, Medium, High}, Medium, level};
    if (any_of(id, {"gemini-3.1-flash-lite", "gemini-3.1-flash-lite-preview", "gemini-3.5-flash-lite"}))
        return {true, {Minimal, Low, Medium, High}, Minimal, level};
    if (id == "gemini-3-flash-preview") return {true, {Minimal, Low, Medium, High}, High, level};
    if (id == "gemini-3.1-pro-preview") return {true, {Low, Medium, High}, High, level};
    if (id == "gemini-3-pro-preview") return {true, {Low, High}, High, level};
    if (id == "gemini-2.5-pro") return {true, {Low, Medium, High}};
    if (id == "gemini-2.5-flash") return {true, {Off, Low, Medium, High}};
    if (id == "gemini-2.5-flash-lite") return {true, {Off, Low, Medium, High}, Off};
    if (any_of(id, {"gemini-2.0-flash", "gemini-2.0-flash-lite"})) return {true};
    if (id.starts_with("gemini-3-") || id.starts_with("gemini-3.") || id.starts_with("gemini-4-"))
        return {false, {Low, Medium, High}, {}, level};
    return {false, {Off, Low, Medium, High}};
}

ReasoningProfile anthropic(std::string_view id) {
    using enum ReasoningEffort;
    constexpr auto adaptive = Control::Adaptive;
    if (any_of(id, {"claude-sonnet-4-6", "claude-opus-4-6"}))
        return {true, {Off, Low, Medium, High, Max}, High, adaptive};
    if (any_of(id, {"claude-opus-4-7", "claude-opus-4-8", "claude-opus-5", "claude-sonnet-5"}))
        return {true, {Off, Low, Medium, High, XHigh, Max}, High, adaptive};
    if (id == "claude-haiku-5-5")
        return {true, {Off, Low, Medium, High, XHigh, Max}, Medium, adaptive};
    if (any_of(id, {"claude-sonnet-5-5", "claude-fable-5", "claude-fable-5-1", "claude-fable-5-2",
                    "claude-mythos-5-2"}))
        return {true, {Low, Medium, High, XHigh, Max}, High, adaptive};
    if (any_of(id, {"claude-opus-5-5", "claude-sonnet-5-6", "claude-opus-5-6"}))
        return {true, {Low, Medium, High, XHigh, Max}, Medium, adaptive};
    if (any_of(id, {"claude-opus-4-5", "claude-opus-4-5-20251101", "claude-sonnet-4-5", "claude-haiku-4-5",
                    "claude-sonnet-4-5-20250929", "claude-haiku-4-5-20251001", "claude-sonnet-4-20250514",
                    "claude-opus-4-20250514", "claude-opus-4-1-20250805", "claude-3-7-sonnet-20250219"}))
        return {true, {Off, Low, Medium, High}};
    if (any_of(id, {"claude-3-5-haiku-20241022", "claude-3-5-sonnet-20241022"})) return {true};
    return {false, {Off, Low, Medium, High}};
}

const Json& field(const Json& object, std::string_view name) {
    static const Json missing;
    const auto it = object.find(name);
    return it == object.end() ? missing : *it;
}

std::optional<bool> supported(const Json& value) {
    const auto& flag = value.is_object() ? field(value, "supported") : value;
    if (flag.is_boolean()) return flag.get<bool>();
    return {};
}

std::optional<Level> parse_level(const Json& item) {
    const auto& value = !item.is_object() ? item :
                        field(item, "effort").is_string() ? field(item, "effort") : field(item, "reasoningEffort");
    if (!value.is_string()) return {};
    const auto& name = value.get_ref<const std::string&>();
    if (name == "none") return Level::Off;
    const auto level = parse_reasoning_effort(name);
    return level == Level::Default ? std::nullopt : level;
}

// Only copy recognized enum values, never labels or descriptions supplied by a remote server.
// 仅复制已识别的枚举值，不保留远程服务提供的标签或说明。
std::optional<ReasoningProfile> listed_levels(const Json& metadata, const Json& reasoning) {
    const auto& snake = field(metadata, "supported_reasoning_efforts");
    const auto& camel = field(metadata, "supportedReasoningEfforts");
    const auto& items = snake.is_array() ? snake : camel.is_array() ? camel : field(reasoning, "levels");
    if (!items.is_array()) return {};
    ReasoningProfile result{true};
    for (const auto& item : items) {
        if (const auto level = parse_level(item); level && !result.allows(*level))
            result.levels.push_back(*level);
    }
    std::ranges::sort(result.levels);
    auto preferred = parse_level(field(metadata, "default_reasoning_effort"));
    if (!preferred) preferred = parse_level(field(metadata, "defaultReasoningEffort"));
    if (!preferred) preferred = parse_level(field(reasoning, "default"));
    if (preferred && result.allows(*preferred)) result.recommended = preferred;
    return result;
}

std::optional<ReasoningProfile> messages_levels(const Json& caps) {
    const auto& effort = field(caps, "effort");
    const auto& types = field(field(caps, "thinking"), "types");
    if (supported(effort) == false || supported(field(types, "adaptive")) == false) {
        // An older endpoint can still support a manual token budget without adaptive effort.
        // 旧端点可能只支持手动 token 预算，不支持自适应推理档位。
        ReasoningProfile manual{true};
        if (supported(field(types, "disabled")) == true) manual.levels.push_back(Level::Off);
        if (supported(field(types, "enabled")) == true)
            manual.levels.insert(manual.levels.end(), {Level::Low, Level::Medium, Level::High});
        return manual;
    }
    if (!effort.is_object()) return {};
    ReasoningProfile result{true, {}, {}, Control::Adaptive};
    bool declared = false;
    for (const auto level : {Level::Low, Level::Medium, Level::High, Level::XHigh, Level::Max}) {
        if (const auto flag = supported(field(effort, reasoning_effort_name(level)))) {
            declared = true;
            if (*flag) result.levels.push_back(level);
        }
    }
    if (!declared) return {};
    if (supported(field(types, "disabled")) == true) result.levels.insert(result.levels.begin(), Level::Off);
    return result;
}
} // namespace（匿名命名空间）

void read_reasoning_capabilities(ModelCapabilities& caps, Api api, const Json& metadata) {
    const auto& features = field(metadata, "capabilities");
    const auto& reasoning = field(features, "reasoning");
    const auto merge_flag = [&](const Json& flag) {
        if (const auto value = supported(flag); value && caps.reasoning != false) caps.reasoning = value;
    };
    merge_flag(reasoning);
    merge_flag(field(metadata, "reasoning"));
    if (api == Api::Messages || api == Api::Gemini)
        merge_flag(field(api == Api::Messages ? features : metadata, "thinking"));
    if (caps.reasoning == false) return;
    if (api == Api::Messages)
        caps.effort_options = messages_levels(features);
    else if (api != Api::Gemini)
        caps.effort_options = listed_levels(metadata, reasoning);
    if (caps.effort_options) caps.reasoning = !caps.effort_options->levels.empty();
}

ReasoningProfile reasoning_profile(Api api, std::string_view id, const ModelCapabilities& caps) {
    if (caps.reasoning == false) return {true};
    auto profile = api == Api::Gemini ? gemini(id) : api == Api::Messages ? anthropic(id) : openai(id, api);
    if (caps.effort_options) {
        // A listing may narrow a known model's controls, but must not restore a forbidden level.
        // 服务商列表可以收窄已知模型的选项，但不能重新开启禁用的档位。
        const auto& advertised = *caps.effort_options;
        if (!profile.known) return advertised;
        if (profile.control != advertised.control) return {true};
        std::erase_if(profile.levels, [&](Level level) { return !advertised.allows(level); });
        if (advertised.recommended) profile.recommended = advertised.recommended;
        if (profile.recommended && !profile.allows(*profile.recommended)) profile.recommended.reset();
    }
    if (!profile.known && profile.levels.empty()) {
        // No automatic menu for unknown IDs. Explicit overrides still work on compatible gateways.
        // 未知标识不自动弹出菜单。兼容网关仍可手动指定推理档位。
        using enum ReasoningEffort;
        profile.levels = {Off, Minimal, Low, Medium, High, XHigh, Max};
    }
    return profile;
}

} // namespace mint（命名空间结束）
