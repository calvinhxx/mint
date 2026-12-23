#pragma once

#include "common/api.h"
#include "common/api_auth.h"
#include "inference/budget.h"
#include "inference/model_options.h"
#include "providers/user_config.h"

#include <span>

namespace mint::routes {

struct ProviderDefaults {
    const char* name;
    Api api;
    const char* model_variable;
    const char* default_model;
    const char* base_variable;
    const char* default_base;
    const char* key_variable;
};

// Only explicit prices flow between matching routes. Catalog rates are resolved independently.
// 仅在路由匹配时继承显式单价。目录费率由各路由独立解析。
struct Route {
    const ProviderDefaults& provider;
    std::string base;
    KeySource key;
    const char* price_variable;
    std::optional<Price> price;
    std::string model{};
};

std::span<const ProviderDefaults> vendors();
Route primary_endpoint(const ModelChoice& choice, const UserConfig& user);
Route primary_route(const ModelChoice& choice, const UserConfig& user);
Route child_route(const ModelChoice& choice, const UserConfig& user, const Route& main, const Route* first = nullptr);

} // namespace mint::routes（命名空间结束）
