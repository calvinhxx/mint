#pragma once

// Re-export unified user/environment configuration from mint_settings alongside provider keychain helpers.
// 复用 mint_settings 中的统一用户与环境变量配置，并导出服务商钥匙串辅助接口。
#include "settings/env_config.h"
#include "settings/user_config.h"

#include <string_view>

namespace mint {

bool keychain_supported() noexcept;
std::string_view keychain_backend_name() noexcept;
void store_provider_key(std::string_view provider, std::string_view key);
void delete_provider_key(std::string_view provider);

} // namespace mint（命名空间结束）
