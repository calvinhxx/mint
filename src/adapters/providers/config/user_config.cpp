#include "providers/user_config.h"
#include "budget_config.h"
#include "routes.h"
#include "common/model_id.h"
#include "core/text.h"
#include "core/reasoning.h"
#include "platform/paths.h"
#include "platform/publication.h"
#include "platform/keychain.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint {
namespace {

using Json = nlohmann::json;
namespace fs = std::filesystem;
constexpr std::size_t max_config_bytes = 64 * 1024;

bool forbidden_key(std::string_view key) {
    for (const auto* name : {"edit", "shell", "api_key", "openai_api_key", "anthropic_api_key",
                             "gemini_api_key", "mint_compat_api_key", "mint_chat_api_key",
                             "subagent_api_key", "subagent2_api_key"}) {
        if (key == name) return true;
    }
    return false;
}

bool official(std::string_view provider) {
    return provider == "openai" || provider == "google" || provider == "anthropic";
}

std::string require_string(const std::string& key, const Json& value) {
    if (!value.is_string())
        throw std::runtime_error("Expected string for config.json key: " + key);
    auto text = value.get<std::string>();
    if (text.empty() || !is_text(text) || text.find_first_of("\r\n") != text.npos)
        throw std::runtime_error("Invalid string for config.json key: " + key);
    return text;
}

std::uint64_t require_uint(const std::string& key, const Json& value,
                           std::uint64_t minimum, std::uint64_t maximum) {
    if (!value.is_number_unsigned())
        throw std::runtime_error("Expected unsigned integer for config.json key: " + key);
    const auto number = value.get<std::uint64_t>();
    if (number < minimum || number > maximum)
        throw std::runtime_error("Out-of-range integer for config.json key: " + key);
    return number;
}

std::optional<std::string> read_regular_config_file(const fs::path& path, std::size_t max_bytes,
                                                     std::string_view label) {
    const auto read = platform::read_regular_file(path, max_bytes);
    switch (read.status) {
    case platform::ReadFileStatus::Ok: return read.content;
    case platform::ReadFileStatus::NotFound: return std::nullopt;
    case platform::ReadFileStatus::NotRegular:
        throw std::runtime_error(std::string(label) + " must be a regular file without symbolic links.");
    case platform::ReadFileStatus::TooLarge:
        throw std::runtime_error(std::string(label) + " exceeds 64 KiB or cannot be sized.");
    case platform::ReadFileStatus::Failed:
        throw std::runtime_error("Cannot read " + std::string(label) + ".");
    }
    throw std::runtime_error("Cannot read " + std::string(label) + ".");
}

} // namespace（匿名命名空间）

UserConfig parse_user_config(std::string_view text) {
    if (text.size() > max_config_bytes)
        throw std::runtime_error("config.json exceeds 64 KiB.");
    const auto normalized = strip_jsonc(text);
    // Reject ambiguous web permissions and limits before duplicate keys are merged.
    // 在合并重复键之前拒绝含义不明确的联网权限与次数限制。
    bool in_web = false, saw_mode = false, saw_searches = false;
    std::set<std::string> names;
    const auto bounded = [&](int depth, Json::parse_event_t event, Json& value) {
        if (depth > 2) throw std::runtime_error("Nesting too deep in config.json.");
        if (event == Json::parse_event_t::key) {
            if (depth == 1) {
                in_web = value == "web";
                if (!names.insert(value.get<std::string>()).second)
                    throw std::runtime_error(in_web ? "Duplicate web key in config.json." : "Duplicate key in config.json.");
            } else if (in_web && depth == 2 && value == "mode") {
                if (saw_mode) throw std::runtime_error("Duplicate web.mode key in config.json.");
                saw_mode = true;
            } else if (in_web && depth == 2 && value == "max_searches") {
                if (saw_searches) throw std::runtime_error("Duplicate web.max_searches key in config.json.");
                saw_searches = true;
            }
        }
        return true;
    };
    const auto data = Json::parse(normalized.begin(), normalized.end(), bounded, false);
    if (data.is_discarded() || !data.is_object())
        throw std::runtime_error("Invalid JSON in config.json. Expected a JSON object.");

    UserConfig config;
    config.loaded = true;
    for (const auto& [key, value] : data.items()) {
        if (forbidden_key(key))
            throw std::runtime_error("config.json cannot grant edit/shell permissions or store API credentials.");
        if (key == "provider") config.provider = require_string(key, value);
        else if (key == "model") config.model = require_string(key, value);
        else if (key == "base_url") config.base_url = require_string(key, value);
        else if (key == "keychain_providers") {
            if (!value.is_array() || value.size() > 3)
                throw std::runtime_error("Expected up to 3 official keychain_providers in config.json.");
            for (const auto& item : value) {
                auto provider = require_string(key, item);
                if (!official(provider))
                    throw std::runtime_error("Expected google, openai or anthropic in keychain_providers.");
                if (std::ranges::find(config.keychain_providers, provider) == config.keychain_providers.end())
                    config.keychain_providers.push_back(std::move(provider));
            }
        } else if (key == "favorite_models") {
            if (!value.is_array() || value.size() > 32)
                throw std::runtime_error("Expected up to 32 favorite_models in config.json.");
            for (const auto& item : value) {
                auto qualified = require_string(key, item);
                const std::string_view full = qualified;
                const auto colon = full.find(':');
                const auto vendors = routes::vendors();
                const auto vendor = std::ranges::find(vendors, full.substr(0, colon), &routes::ProviderDefaults::name);
                if (colon == full.npos || vendor == vendors.end() || !valid_model_id(full.substr(colon + 1)) ||
                    (vendor->api == Api::Gemini && !valid_gemini_id(full.substr(colon + 1))))
                    throw std::runtime_error("Expected PROVIDER:MODEL in config.json favorite_models.");
                auto& favorites = config.favorite_models;
                if (std::ranges::find(favorites, qualified) == favorites.end())
                    favorites.push_back(std::move(qualified));
            }
        } else if (key == "price_per_mtok") {
            const auto text_val = require_string(key, value);
            static_cast<void>(parse_price("price_per_mtok", text_val));
            config.price_per_mtok = text_val;
        } else if (key == "subagent_provider") config.subagent_provider = require_string(key, value);
        else if (key == "subagent_model") config.subagent_model = require_string(key, value);
        else if (key == "subagent_base_url") config.subagent_base_url = require_string(key, value);
        else if (key == "subagent_price_per_mtok") {
            const auto text_val = require_string(key, value);
            static_cast<void>(parse_price("subagent_price_per_mtok", text_val));
            config.subagent_price_per_mtok = text_val;
        } else if (key == "summary_mode") {
            const auto mode = require_string(key, value);
            if (mode != "local" && mode != "semantic")
                throw std::runtime_error("Expected config.json summary_mode to be local or semantic.");
            config.summary_mode = mode;
        } else if (key == "sandbox") {
            const auto mode = require_string(key, value);
            if (mode != "off" && mode != "workspace-write" && mode != "read-only")
                throw std::runtime_error("Expected config.json sandbox to be off, workspace-write or read-only.");
            config.sandbox = mode;
        } else if (key == "web") {
            if (!value.is_object() || value.empty())
                throw std::runtime_error("Expected config.json web to contain mode or max_searches.");
            for (const auto& [name, field] : value.items()) {
                if (name == "mode") {
                    const auto mode = require_string("web.mode", field);
                    if (mode != "auto" && mode != "ask" && mode != "off")
                        throw std::runtime_error("Expected config.json web.mode to be auto, ask or off.");
                    config.web_mode = mode;
                } else if (name == "max_searches") {
                    config.max_web_searches = static_cast<std::size_t>(
                        require_uint("web.max_searches", field, 0, UserConfig::web_search_limit));
                } else {
                    throw std::runtime_error("Unknown key in config.json web. Expected mode or max_searches.");
                }
            }
        } else if (key == "max_steps") {
            config.max_steps = static_cast<std::size_t>(require_uint(key, value, 1, UserConfig::step_limit));
        } else if (key == "max_calls") {
            config.max_calls = static_cast<std::size_t>(require_uint(key, value, 0, UserConfig::tool_call_limit));
        } else if (key == "max_parallel_reads") {
            config.max_parallel_reads = static_cast<std::size_t>(require_uint(key, value, 1, 8));
        } else if (key == "max_subagents") {
            config.max_subagents = static_cast<std::size_t>(require_uint(key, value, 1, 8));
        } else if (key == "max_output_tokens") {
            config.max_output_tokens = require_uint(key, value, TurnBudget::minimum_output, 1'000'000);
        } else if (key == "turn_input_tokens") {
            config.turn_input_tokens = require_uint(key, value, 1, 100'000'000);
        } else if (key == "turn_output_tokens") {
            config.turn_output_tokens = require_uint(key, value, TurnBudget::minimum_output, 100'000'000);
        } else if (key == "turn_usd") {
            const auto usd = require_string(key, value);
            if (!budget_config::decimal("turn_usd", usd, 1'000'000'000, 1000))
                throw std::runtime_error("Invalid value for turn_usd");
            config.turn_usd = usd;
        } else if (key == "summary_usd") {
            const auto usd = require_string(key, value);
            static_cast<void>(budget_config::decimal("summary_usd", usd, 1'000'000'000, 1000));
            config.summary_usd = usd;
        } else if (key == "run_usd") {
            const auto usd = require_string(key, value);
            static_cast<void>(budget_config::decimal("run_usd", usd, 1'000'000'000, 1000));
            config.run_usd = usd;
        } else if (key == "max_retries") {
            config.max_retries = static_cast<std::size_t>(require_uint(key, value, 0, 5));
        } else if (key == "reasoning_effort") {
            const auto level = require_string(key, value);
            if (!parse_reasoning_effort(level))
                throw std::runtime_error("Invalid config.json reasoning_effort. See mint --help for levels.");
            config.reasoning_effort = level;
        } else {
            throw std::runtime_error("Unknown key in config.json: " + key);
        }
    }
    return config;
}

namespace {

std::string credential_store_label() {
    const auto name = platform::keychain_backend_name();
    if (name.empty() || name == "unavailable") return "Credential store";
    return std::string(name);
}

} // namespace（匿名命名空间）

bool keychain_supported() noexcept { return platform::keychain_available(); }

std::string_view keychain_backend_name() noexcept { return platform::keychain_backend_name(); }

void store_provider_key(std::string_view provider, std::string_view key) {
    if (!official(provider))
        throw std::runtime_error(credential_store_label() + " requires a supported official provider.");
    if (key.empty() || key.size() > 4096 || !std::ranges::all_of(key, [](char c) { return c > 32 && c < 127; }))
        throw std::runtime_error("Expected a nonempty API key without spaces or control characters.");
    const auto entries = routes::vendors();
    const auto item = std::ranges::find(entries, provider, &routes::ProviderDefaults::name);
    if (item == entries.end()) throw std::runtime_error("Unknown provider.");
    platform::store_keychain_key(item->key_variable, key);
}

void delete_provider_key(std::string_view provider) {
    if (!official(provider))
        throw std::runtime_error(credential_store_label() + " requires a supported official provider.");
    const auto entries = routes::vendors();
    const auto item = std::ranges::find(entries, provider, &routes::ProviderDefaults::name);
    if (item == entries.end()) throw std::runtime_error("Unknown provider.");
    platform::delete_keychain_key(item->key_variable);
}

std::string change_model_preference(std::string_view text, std::string_view action,
                                    std::string_view provider, std::string_view model) {
    const auto normalized = strip_jsonc(text);
    const auto current = parse_user_config(normalized);
    auto data = nlohmann::ordered_json::parse(normalized);
    if (action == "keychain") {
        auto providers = current.keychain_providers;
        if (std::ranges::find(providers, provider) == providers.end()) providers.emplace_back(provider);
        data["keychain_providers"] = providers;
    } else if (action == "unkeychain") {
        auto providers = current.keychain_providers;
        std::erase(providers, provider);
        data["keychain_providers"] = providers;
    } else if (action == "default") {
        // Never move a user-specific endpoint or price override onto a different provider.
        // 禁止将用户自定义端点或费率自动带到另一个服务商。
        if ((current.base_url || current.price_per_mtok || current.subagent_base_url) &&
            current.provider.value_or("openai") != provider)
            throw std::runtime_error("Review provider-specific endpoint or price overrides in config.json first.");
        const auto vendors = routes::vendors();
        const auto item = std::ranges::find(vendors, provider, &routes::ProviderDefaults::name);
        if (item == vendors.end() || !valid_model_id(model) || (item->api == Api::Gemini && !valid_gemini_id(model)))
            throw std::runtime_error("Invalid provider or model.");
        data["provider"] = provider;
        data["model"] = model;
    } else if (action == "favorite" || action == "unfavorite") {
        auto favorites = current.favorite_models;
        const auto id = std::string(provider) + ":" + std::string(model);
        std::erase(favorites, id);
        if (action == "favorite") favorites.insert(favorites.begin(), id);
        data["favorite_models"] = favorites;
    } else {
        throw std::runtime_error("Unknown model preference.");
    }
    auto updated = data.dump(2) + "\n";
    static_cast<void>(parse_user_config(updated));
    return updated;
}

UserConfig load_user_config() {
    const auto home = platform::mint_home();
    if (!home) return {};
    const auto text = read_regular_config_file(*home / "config.json", max_config_bytes, "config.json");
    return text ? parse_user_config(*text) : UserConfig{};
}

} // namespace mint（命名空间结束）
