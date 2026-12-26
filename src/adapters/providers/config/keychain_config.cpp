#include "providers/user_config.h"
#include "config/routes.h"
#include "platform/keychain.h"

#include <algorithm>
#include <stdexcept>
#include <string>

namespace mint {
namespace {

bool official(std::string_view provider) {
    return provider == "openai" || provider == "google" || provider == "anthropic";
}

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

} // namespace mint（命名空间结束）
