#pragma once

#include "common/api.h"

#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

// Only interactive imports populate this registry-local store, between turns.
// 仅在轮次之间由交互式命令载入密钥，存储范围限于当前模型注册表。
struct SessionKeys {
    std::map<std::string, std::string> values;
    // Live enrollment is shared by the registry and every already-configured official route.
    // 注册表和已配置的官方路由共享实时凭据存储开关。
    std::vector<std::string> keychain_providers;
};

struct UserKeyAvailable : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct KeySource {
    std::string variable;
    bool keychain = false;
    std::string_view official_provider{};
    std::shared_ptr<const SessionKeys> session{};
    bool uses_keychain() const;
    bool can_import() const;
};

std::string api_key(const KeySource& source);
std::vector<std::string> api_headers(Api api, const std::string& key);

} // namespace mint（命名空间结束）
