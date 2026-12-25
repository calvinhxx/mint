#include "platform/keychain.h"

#include <stdexcept>

namespace mint::platform {

bool has_user_environment_key(std::string_view) { return false; }

std::string read_user_environment_key(std::string_view) {
    throw std::runtime_error("Windows user environment keys are unavailable on this platform.");
}

} // namespace mint::platform（命名空间结束）
