#pragma once

#include <string>
#include <string_view>

namespace mint::platform {

bool keychain_available() noexcept;
std::string_view keychain_backend_name() noexcept;
void store_keychain_key(std::string_view account, std::string_view key);
std::string read_keychain_key(std::string_view account);
void delete_keychain_key(std::string_view account);

// Probe only the variable's metadata until the user explicitly requests a local import.
// 用户明确要求在本地载入之前，只探测变量的元数据。
bool has_user_environment_key(std::string_view name);
std::string read_user_environment_key(std::string_view name);

} // namespace mint::platform（命名空间结束）
