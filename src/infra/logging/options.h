#pragma once

#include "logging/log.h"

namespace mint::logging::detail {

Level configured_level(Level fallback) noexcept;
std::filesystem::path configured_file();

} // namespace mint::logging::detail（命名空间结束）
