#include "routes.h"
#include "budget_config.h"
#include "common/model_id.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace mint::routes {
namespace {

std::string setting(const char* name, const std::string& fallback) {
    const auto* value = std::getenv(name);
    if (!value) return fallback;
    if (!*value) throw std::runtime_error(std::string("Empty configuration for ") + name);
    return value;
}

std::string model_name(const std::optional<std::string>& flag, const char* name, const std::string& fallback) {
    const auto model = flag ? *flag : setting(name, fallback);
    if (!valid_model_id(model))
        throw std::runtime_error(std::string("Invalid model name for ") + name);
    return model;
}

std::string base_url(const char* name, const std::string& fallback) {
    auto base = setting(name, fallback);
    while (base.ends_with('/')) base.pop_back();
    if (base.empty()) throw std::runtime_error(std::string("Invalid configuration for ") + name);
    return base;
}

} // namespace（匿名命名空间）

std::span<const ProviderDefaults> vendors() {
    static constexpr ProviderDefaults providers[] = {
        {"openai", Api::Responses, "OPENAI_MODEL", "gpt-5.4-mini", "OPENAI_BASE_URL",
         openai_base, "OPENAI_API_KEY"},
        {"openai-compatible", Api::CompatibleResponses, "MINT_COMPAT_MODEL", "", "MINT_COMPAT_BASE_URL",
         "", "MINT_COMPAT_API_KEY"},
        {"openai-chat", Api::ChatCompletions, "MINT_CHAT_MODEL", "", "MINT_CHAT_BASE_URL",
         "", "MINT_CHAT_API_KEY"},
        {"ollama", Api::ChatCompletions, "OLLAMA_MODEL", "", "OLLAMA_BASE_URL",
         "http://127.0.0.1:11434/v1", "OLLAMA_API_KEY"},
        {"anthropic", Api::Messages, "ANTHROPIC_MODEL", "claude-sonnet-5-5", "ANTHROPIC_BASE_URL",
         anthropic_base, "ANTHROPIC_API_KEY"},
        {"google", Api::Gemini, "GEMINI_MODEL", "gemini-3.1-flash-lite", "GEMINI_BASE_URL",
         google_base, "GEMINI_API_KEY"}
    };
    return providers;
}

namespace {
const ProviderDefaults& defaults(std::string_view name) {
    for (const auto& provider : vendors())
        if (provider.name == name) return provider;
    throw std::runtime_error("Unknown provider. Choose openai, openai-compatible, openai-chat, ollama, anthropic or google.");
}

bool matches(const ProviderDefaults& vendor, const UserConfig& user) {
    return vendor.name == user.provider.value_or("openai");
}

KeySource key_source(const ProviderDefaults& vendor, std::string_view base, const UserConfig& user) {
    // A stored key is bound to the official endpoint, including on inherited child routes.
    // 包括子代理继承的路由，已保存的密钥只用于对应的官方服务端点。
    const auto& names = user.keychain_providers;
    const bool opted_in = std::ranges::find(names, vendor.name) != names.end();
    const bool official = base == vendor.default_base &&
                          (base == openai_base || base == anthropic_base || base == google_base);
    return {vendor.key_variable, opted_in && official, official ? vendor.name : ""};
}

} // namespace（匿名命名空间）

Route primary_endpoint(const ModelChoice& choice, const UserConfig& user) {
    const auto& vendor = defaults(choice.provider ? *choice.provider
                                                  : setting("MINT_PROVIDER", user.provider.value_or("openai")));
    const bool selected = matches(vendor, user);
    auto base = base_url(vendor.base_variable, selected && user.base_url ? *user.base_url : vendor.default_base);
    constexpr auto price_var = "MINT_PRICE_PER_MTOK";
    auto key = key_source(vendor, base, user);
    return {vendor, std::move(base), std::move(key), price_var,
            price_override(price_var, selected ? user.price_per_mtok : std::nullopt)};
}

Route primary_route(const ModelChoice& choice, const UserConfig& user) {
    auto route = primary_endpoint(choice, user);
    const auto& vendor = route.provider;
    route.model = model_name(choice.model, vendor.model_variable,
                             matches(vendor, user) && user.model ? *user.model : vendor.default_model);
    return route;
}

Route child_route(const ModelChoice& choice, const UserConfig& user, const Route& main, const Route* first) {
    const auto& [flag, model_flag] = choice;
    const auto* provider_var = first ? "MINT_SUBAGENT2_PROVIDER" : "MINT_SUBAGENT_PROVIDER";
    const auto* model_var = first ? "MINT_SUBAGENT2_MODEL" : "MINT_SUBAGENT_MODEL";
    const auto* base_var = first ? "MINT_SUBAGENT2_BASE_URL" : "MINT_SUBAGENT_BASE_URL";
    const auto* key_var = first ? "MINT_SUBAGENT2_API_KEY" : "MINT_SUBAGENT_API_KEY";
    const auto* price_var = first ? "MINT_SUBAGENT2_PRICE_PER_MTOK" : "MINT_SUBAGENT_PRICE_PER_MTOK";
    const auto& fallback = first ? *first : main;
    const auto configured = first ? std::string(first->provider.name)
                                  : user.subagent_provider.value_or(main.provider.name);
    const auto& vendor = defaults(flag ? *flag : setting(provider_var, configured));
    const bool match_user_child = !first && (user.subagent_provider ? vendor.name == *user.subagent_provider
                                                                   : matches(vendor, user));

    // Compatible gateways never inherit the official provider's key, even on the same URL.
    // 即使地址相同，兼容网关也不继承官方服务的密钥。
    const Route* source = nullptr;
    if (&fallback.provider == &vendor) source = &fallback;
    else if (&main.provider == &vendor) source = &main;

    const bool configured_base = match_user_child && user.subagent_base_url;
    const bool dedicated_base = configured_base || std::getenv(base_var);
    std::string original;
    if (source) original = source->base;
    else if (!dedicated_base || *vendor.default_base || std::getenv(vendor.base_variable))
        original = base_url(vendor.base_variable, vendor.default_base);
    auto base = base_url(base_var, configured_base ? *user.subagent_base_url : original);
    auto key = source ? source->key : key_source(vendor, base, user);
    if (base != original || std::getenv(key_var)) key = {key_var};

    std::string model;
    if (model_flag || std::getenv(model_var)) model = model_name(model_flag, model_var, "");
    else if (match_user_child && user.subagent_model) model = model_name(user.subagent_model, model_var, "");
    else if (source) model = source->model;
    else model = model_name({}, vendor.model_variable, vendor.default_model);

    const auto inherited = source && base == original && model == source->model ? source->price : std::nullopt;
    const auto price = price_override(price_var, match_user_child ? user.subagent_price_per_mtok : std::nullopt,
                                      inherited);
    return {vendor, std::move(base), key, price_var, price, std::move(model)};
}

} // namespace mint::routes（命名空间结束）
