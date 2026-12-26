#include "common/api_auth.h"
#include "platform/keychain.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

namespace mint {

bool KeySource::uses_keychain() const {
    if (std::getenv(variable.c_str()) || official_provider.empty()) return false;
    if (!session) return keychain;
    const auto& enabled = session->keychain_providers;
    return std::ranges::find(enabled, official_provider) != enabled.end();
}

bool KeySource::can_import() const {
    return !official_provider.empty() && !std::getenv(variable.c_str()) && !uses_keychain() &&
           (!session || !session->values.contains(variable)) && platform::has_user_environment_key(variable);
}

std::string api_key(const KeySource& source) {
    const auto* value = std::getenv(source.variable.c_str());
    std::string key;
    if (value) key = value;
    else if (source.uses_keychain()) key = platform::read_keychain_key(source.variable);
    else if (!source.official_provider.empty() && source.session && source.session->values.contains(source.variable))
        key = source.session->values.at(source.variable);
    else if (source.can_import())
        throw UserKeyAvailable(source.variable + " is set in Windows user variables but missing from this process. "
            "Run /connect " + std::string(source.official_provider) + " env in Mint or restart your terminal.");
    key.erase(0, key.find_first_not_of(" \t\r\n"));
    if (!key.empty()) key.erase(key.find_last_not_of(" \t\r\n") + 1);
    if (key.empty() || key.find_first_of("\r\n") != key.npos || key.find('\0') != key.npos)
        throw std::runtime_error("Set " + source.variable + " for this provider.");
    return key;
}

std::vector<std::string> api_headers(Api api, const std::string& key) {
    std::vector<std::string> headers;
    const bool messages = api == Api::Messages;
    const auto* prefix = api == Api::Gemini ? "x-goog-api-key: " : messages ? "x-api-key: " : "Authorization: Bearer ";
    if (!key.empty()) headers.push_back(prefix + key);
    if (messages) headers.emplace_back("anthropic-version: 2023-06-01");
    return headers;
}

} // namespace mint（命名空间结束）
