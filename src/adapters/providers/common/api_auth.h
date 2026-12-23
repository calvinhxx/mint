#pragma once

#include "common/api.h"

#include <string>
#include <vector>

namespace mint {

struct KeySource {
    std::string variable;
    bool keychain = false;
    bool uses_keychain() const;
};

std::string api_key(const KeySource& source);
std::vector<std::string> api_headers(Api api, const std::string& key);

} // namespace mint（命名空间结束）
