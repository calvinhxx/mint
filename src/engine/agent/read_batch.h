#pragma once

#include "core/model.h"
#include "tools/tool_registry.h"

#include <span>

namespace mint {

const ToolSpec& read_files_spec();
std::vector<ToolCall> expand_reads(std::span<const ToolCall> calls);
void group_reads(Step& step, std::span<const ToolCall> expanded, ToolRegistry::TurnCache& cache);

} // namespace mint（命名空间结束）
