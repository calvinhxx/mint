#pragma once

#include "tools/tool_registry.h"

#include <functional>
#include <string>

namespace mint {

// The host authorizes and charges each new search before the tool contacts Exa.
// 工具联系 Exa 前，宿主先批准并计入每次新搜索。
void add_web_search(ToolRegistry& registry, std::function<void(const std::string&)> reserve,
                    const std::string& loopback_url = {});

} // namespace mint（命名空间结束）
