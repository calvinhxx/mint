#pragma once

#include <string>
#include <string_view>

namespace mint::http {

std::string windows_local_proxy(std::string_view host);
std::string select_windows_proxy(std::string_view host, std::wstring_view proxy, std::wstring_view exceptions);

} // namespace mint::http（命名空间结束）
