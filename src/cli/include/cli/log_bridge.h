#pragma once

#include "runtime/event.h"

namespace mint {

struct CliOptions;
void log_startup(const CliOptions& cli);

// Log a RuntimeEvent with stable key=value fields and no prompts, credentials,
// tool arguments, or file contents.
// 以稳定的 key=value 字段记录 RuntimeEvent，不包含提示词、凭据、工具参数或文件内容。
void log_runtime_event(const RuntimeEvent& event);

} // namespace mint（命名空间结束）
