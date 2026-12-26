#include "providers/provider_config.h"
#include "providers/model_registry.h"
#include "providers/user_config.h"
#include "config/budget_config.h"
#include "config/routes.h"
#include "catalog/model_capabilities.h"
#include "catalog/model_discovery.h"
#include "catalog/model_pricing.h"
#include "catalog/models_dev.h"
#include "catalog/reasoning_profile.h"
#include "anthropic/anthropic.h"
#include "common/api_auth.h"
#include "common/model_id.h"
#include "google/gemini.h"
#include "openai/openai.h"
#include "openai_chat/chat_completions.h"
#include "platform/keychain.h"
#include "transport/http.h"

#include <algorithm>
#include <cstdlib>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

bool is_loopback_endpoint(const std::string& base) noexcept {
    try {
        HttpClient::validate_base_url(base, true);
        return true;
    } catch (...) {
        return false;
    }
}

bool has_explicit_usd_limit(const UserConfig& defaults) noexcept {
    const auto non_empty_env = [](const char* name) {
        const auto* val = std::getenv(name);
        return val && *val;
    };
    return non_empty_env("MINT_RUN_USD") || non_empty_env("MINT_TURN_USD") ||
           (defaults.run_usd && !defaults.run_usd->empty()) ||
           (defaults.turn_usd && !defaults.turn_usd->empty());
}

ModelProfile resolve_profile(const routes::Route& route, const ModelRegistry& registry,
                             const ModelCatalog* catalog, std::uint64_t context_ceiling,
                             bool allow_unpriced) {
    const auto& [vendor, base, key, price_var, rate, model] = route;
    if (vendor.api == Api::Gemini && !valid_gemini_id(model))
        throw std::runtime_error("Invalid Gemini model ID. Specify the model name without the models/ prefix.");
    CatalogEntry entry{model, model_capabilities(vendor.api, base, model),
                       rate ? rate : builtin_price(vendor.api, model, base)};
    // Default loopback Ollama routes to free local pricing with no API key required.
    // 默认将回环地址的 Ollama 路由视为免费本地模型，无需 API 密钥或手动配置价格。
    if (!entry.price && vendor.name == std::string_view("ollama") && is_loopback_endpoint(base)) {
        entry.price = Price{0, 0, 0};
        entry.price_origin = "local loopback";
    }
    // Keep account-specific limits on the route that supplied them. Never trust a list for prices.
    // 账号专属限制仅用于原路由，模型列表中的价格不参与计费。
    if (catalog && !catalog->local_only && catalog->provider == vendor.name && catalog->base_url == base &&
        key.variable == vendor.key_variable) {
        const auto found = std::ranges::find(catalog->entries, model, &CatalogEntry::id);
        if (found != catalog->entries.end()) entry.capabilities = found->capabilities;
    }
    registry.enrich(vendor.name, base, entry);
    if (!entry.capabilities.other_api.empty()) {
        const char* hint = " model. Choose a Responses model with function calling.";
        if (vendor.api == Api::Gemini) hint = " model. Choose a Gemini text model with function calling.";
        else if (vendor.api == Api::Messages) hint = " model. Choose a Messages model with function calling.";
        else if (vendor.api == Api::ChatCompletions) hint = " model. Choose a Chat Completions model with function calling.";
        throw std::runtime_error(std::string(entry.capabilities.other_api) + hint);
    }
    if (const auto reason = entry.capabilities.incompatibility(); !reason.empty())
        throw std::runtime_error(std::string(reason));
    if (!entry.price) {
        if (allow_unpriced) {
            // Allow unpriced models under token limits when no explicit USD cap is configured.
            // 未配置显式美元上限时，允许未知价格模型按 token 上限运行。
            entry.price = Price::unknown_rate();
            entry.price_origin = "unpriced (token limits only)";
        } else {
            auto hint = std::string("Set ") + price_var + " for this model and API endpoint";
            if (registry.can_download() && *vendor.default_base && base == vendor.default_base)
                hint += " (or run mint --sync-models, or set MINT_ALLOW_UNPRICED=1 to run with token limits only).";
            else
                hint += " (or set MINT_ALLOW_UNPRICED=1 to run with token limits only).";
            throw std::runtime_error(hint);
        }
    }
    // Apply the local ceiling after merging account, built-in and public limits for this route.
    // 合并此路由的账号、内置及公开限制后，再应用本地窗口上限。
    const auto& caps = entry.capabilities;
    ModelWindow window{caps.context_tokens.value_or(0), caps.max_input_tokens.value_or(0),
                       caps.max_output_tokens.value_or(0)};
    if (context_ceiling && (!window.context || context_ceiling < window.context))
        window.context = context_ceiling;
    return {model, base, *entry.price, entry.price_source(registry.stale()), window, rate.has_value(),
            reasoning_profile(vendor.api, model, caps)};
}

KeySource bind_key(KeySource key, const std::shared_ptr<SessionKeys>& keys) {
    if (!key.official_provider.empty()) key.session = keys;
    return key;
}

std::unique_ptr<Provider> build(const routes::Route& route, ModelProfile profile, std::size_t max_retries,
                                const std::shared_ptr<SessionKeys>& keys) {
    const auto api = route.provider.api;
    auto key = bind_key(route.key, keys);
    if (api == Api::Gemini) return std::make_unique<Gemini>(std::move(profile), key, max_retries);
    if (api == Api::Messages) return std::make_unique<AnthropicMessages>(std::move(profile), key, max_retries);
    if (api == Api::ChatCompletions) return std::make_unique<OpenAIChat>(std::move(profile), key, max_retries);
    return std::make_unique<OpenAIResponses>(std::move(profile), key, api, max_retries);
}

} // namespace（匿名命名空间）

ModelCatalog discover_models(const ModelChoice& choice, const std::function<bool()>& cancelled) {
    return ModelRegistry{}.discover(choice, false, cancelled);
}

bool ModelRegistry::import_user_key(std::string_view name) {
    const auto route = routes::primary_endpoint({std::string(name), {}}, defaults_);
    const auto key = bind_key(route.key, session_keys_);
    if (!key.can_import()) return false;
    session_keys_->values.emplace(key.variable, platform::read_user_environment_key(key.variable));
    return true;
}

void ModelRegistry::set_keychain_provider(std::string_view provider, bool enabled) {
    // Update the in-memory keychain list so newly stored or removed keys take effect immediately.
    // 即时更新内存中的凭据服务商列表，使刚保存或删除的密钥无需重启即可生效。
    auto& providers = session_keys_->keychain_providers;
    if (enabled) {
        if (std::ranges::find(providers, provider) == providers.end())
            providers.emplace_back(provider);
    } else {
        std::erase(providers, provider);
    }
}

std::vector<ProviderStatus> ModelRegistry::providers(const ModelChoice& active) const {
    const auto* env = std::getenv("MINT_PROVIDER");
    const auto current = active.provider.value_or(env ? env : defaults_.provider.value_or("openai"));
    std::vector<ProviderStatus> result;
    for (const auto& vendor : routes::vendors()) {
        ProviderStatus state{vendor.name, api_protocol_name(vendor.api), current == vendor.name};
        state.setup = std::string("Key variable  ") + vendor.key_variable +
                      "\nModel variable  " + vendor.model_variable +
                      "\nEndpoint variable  " + vendor.base_variable +
                      (*vendor.default_base ? "  (optional)" : "  (required)");
        try {
            const auto route = routes::primary_endpoint({vendor.name, {}}, defaults_);
            const auto key = bind_key(route.key, session_keys_);
            state.custom_endpoint = route.base != vendor.default_base;
            state.keychain_supported = keychain_supported() && !key.official_provider.empty();
            state.keychain = key.uses_keychain();
            if (vendor.name == std::string_view("ollama") &&
                !std::getenv("OLLAMA_MODEL") && !std::getenv("OLLAMA_BASE_URL") &&
                defaults_.provider != "ollama") {
                state.issue = "Set OLLAMA_MODEL or OLLAMA_BASE_URL (or pass --provider ollama --model NAME).";
            } else {
                const bool ollama_local = vendor.name == std::string_view("ollama") &&
                                          !route.price && is_loopback_endpoint(route.base);
                const bool anonymous = ollama_local || (route.price && route.price->free());
                HttpClient::validate_base_url(route.base, anonymous);
                // Listing providers must not trigger a system Keychain prompt.
                // 列举服务商时不触发系统钥匙串提示。
                if (!anonymous && !state.keychain) static_cast<void>(api_key(key));
                if (state.keychain && !state.keychain_supported)
                    state.issue = "Keychain unavailable. Set " + route.key.variable + ".";
            }
        } catch (const UserKeyAvailable& error) {
            state.issue = error.what();
            state.user_key_available = true;
        } catch (const std::runtime_error& error) {
            state.issue = error.what();
        }
        result.push_back(std::move(state));
    }
    return result;
}

ModelCatalog ModelRegistry::local_catalog(const ModelChoice& choice) const {
    const auto endpoint = routes::primary_endpoint(choice, defaults_);
    const auto& vendor = endpoint.provider;
    const auto& base = endpoint.base;
    const auto rates = builtin_rates(vendor.api, base);
    // Public IDs and prices belong only to the exact official endpoint, never to a custom gateway.
    // 公开模型名和费率仅属于对应的官方端点，不适用于自定义网关。
    if (rates.empty()) return {};
    ModelCatalog local{vendor.name, base, {}, "Local suggestions only. Account access unverified.",
                       endpoint.price.has_value(), true};
    std::set<std::string, std::less<>> seen;
    const auto append = [&](std::string_view id) {
        if (id.empty() || !seen.emplace(id).second) return;
        CatalogEntry entry{std::string(id), model_capabilities(vendor.api, base, id),
                           endpoint.price ? endpoint.price : builtin_price(vendor.api, id, base)};
        enrich(vendor.name, base, entry);
        if (entry.price && entry.capabilities.incompatibility().empty())
            local.entries.push_back(std::move(entry));
    };
    append(vendor.default_model);
    for (const auto& rate : rates) append(rate.name);
    if (snapshot_) {
        const auto it = snapshot_->providers.find(vendor.name);
        if (it != snapshot_->providers.end())
            for (const auto& [id, entry] : it->second) append(id);
    }
    return local;
}

ModelCatalog ModelRegistry::discover(const ModelChoice& choice, bool refresh, const std::function<bool()>& cancelled) {
    // Listing needs an endpoint and the explicit rate for anonymous loopback access, never a model ID.
    // 发现模型只需要端点和匿名回环访问的显式费率，不要求先配置模型名。
    const auto endpoint = routes::primary_endpoint(choice, defaults_);
    const auto& vendor = endpoint.provider;
    const auto& base = endpoint.base;
    const auto& rate = endpoint.price;
    const bool ollama_local = vendor.name == std::string_view("ollama") && !rate && is_loopback_endpoint(base);
    const bool anonymous = ollama_local || (rate && rate->free());
    std::vector<CatalogEntry> entries;
    try {
        entries = fetch_models(vendor.api, base, bind_key(endpoint.key, session_keys_), anonymous, cancelled);
    } catch (const HttpConnectionError& error) {
        throw CatalogConnectionError(error.what());
    }
    const bool supported = *vendor.default_base && base == vendor.default_base;
    if (supported) update(refresh, cancelled);
    for (auto& entry : entries) {
        entry.price = rate ? rate
                           : (ollama_local ? std::optional<Price>(Price{0, 0, 0})
                                           : builtin_price(vendor.api, entry.id, base));
        if (ollama_local && !rate) entry.price_origin = "local loopback";
        enrich(vendor.name, base, entry);
        auto profile = reasoning_profile(vendor.api, entry.id, entry.capabilities);
        if (profile.known) {
            entry.capabilities.reasoning = !profile.levels.empty();
            entry.capabilities.effort_options = std::move(profile);
        }
    }
    return {vendor.name, base, std::move(entries), supported ? status_ : "", rate.has_value()};
}

ModelRouter configured_models(const ModelOptions& options, const ModelCatalog* catalog) {
    return ModelRegistry{}.configure(options, catalog);
}

ModelRouter ModelRegistry::configure(const ModelOptions& options, const ModelCatalog* catalog) const {
    if (options.parallel_subagents && !options.delegation)
        throw std::runtime_error("--parallel-subagents requires --delegate.");
    if ((options.children[1].provider || options.children[1].model) && !options.parallel_subagents)
        throw std::runtime_error("Subagent 2 options require --delegate and --parallel-subagents.");
    if (options.children[0].model && !options.delegation)
        throw std::runtime_error("--subagent-model requires --delegate.");
    if (options.children[0].provider && !options.delegation)
        throw std::runtime_error("--subagent-provider requires --delegate.");
    auto limits = budget_limits_from_env(defaults_);
    const auto max_retries = budget_env_count("MINT_MAX_RETRIES", defaults_.max_retries.value_or(2), 0, 5);
    const auto target = budget_env_count("MINT_CONTEXT_BYTES", 0, 4096, 16 * 1024 * 1024);
    const auto ceiling = budget_env_count("MINT_CONTEXT_TOKENS", 0, 1024, 1'000'000'000);
    const auto* unpriced_env = std::getenv("MINT_ALLOW_UNPRICED");
    const bool allow_unpriced = unpriced_env && std::string_view(unpriced_env) == "1" && !has_explicit_usd_limit(defaults_);
    const auto primary = routes::primary_route(options.primary, defaults_);
    auto profile = resolve_profile(primary, *this, catalog, ceiling, allow_unpriced);
    limits.price = profile.price;

    const auto make_child = [&](const routes::Route& route) {
        return build(route, resolve_profile(route, *this, catalog, ceiling, allow_unpriced), max_retries, session_keys_);
    };
    std::unique_ptr<Provider> child, second;
    if (options.delegation) {
        const auto first = routes::child_route(options.children[0], defaults_, primary);
        child = make_child(first);
        if (options.parallel_subagents)
            second = make_child(routes::child_route(options.children[1], defaults_, primary, &first));
    }
    return ModelRouter(build(primary, std::move(profile), max_retries, session_keys_), std::move(child), limits, target,
                       std::move(second));
}

} // namespace mint（命名空间结束）
