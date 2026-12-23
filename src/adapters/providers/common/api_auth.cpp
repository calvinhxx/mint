#include "common/api_auth.h"
#include "platform/keychain.h"

#include <cstdlib>
#include <stdexcept>

namespace mint {

bool KeySource::uses_keychain() const {
    return keychain && !std::getenv(variable.c_str());
}

std::string api_key(const KeySource& source) {
    const auto* value = std::getenv(source.variable.c_str());
    std::string key;
    if (value) key = value;
    else if (source.keychain) key = platform::read_keychain_key(source.variable);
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
