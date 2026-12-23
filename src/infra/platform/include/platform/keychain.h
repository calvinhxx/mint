#pragma once

#include <string>
#include <string_view>

namespace mint::platform {

bool keychain_available() noexcept;
void store_keychain_key(std::string_view account, std::string_view key);
std::string read_keychain_key(std::string_view account);

} // namespace mint::platform（命名空间结束）
