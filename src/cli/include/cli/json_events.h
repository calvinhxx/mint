#pragma once

#include "protocol/events.h"

#include <cstdio>
#include <string_view>

namespace mint {

void write_json_line(FILE* stream, std::string_view line);

} // namespace mint（命名空间结束）
