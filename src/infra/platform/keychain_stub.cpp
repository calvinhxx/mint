#include "platform/keychain.h"

#include <stdexcept>

namespace mint::platform {

bool keychain_available() noexcept { return false; }
std::string_view keychain_backend_name() noexcept { return "unavailable"; }
void store_keychain_key(std::string_view, std::string_view) {
    throw std::runtime_error("Keychain storage is unavailable on this platform.");
}
std::string read_keychain_key(std::string_view) {
    throw std::runtime_error("Keychain storage is unavailable. Configure the provider environment variable.");
}
void delete_keychain_key(std::string_view) {
    throw std::runtime_error("Keychain storage is unavailable on this platform.");
}

} // namespace mint::platform（命名空间结束）
