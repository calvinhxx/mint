#include "cli/json_events.h"

#include <mutex>

namespace mint {

void write_json_line(FILE* stream, std::string_view line) {
    // Live controls and streamed model events must publish whole lines.
    // 实时控制响应和模型流式事件必须按完整行输出。
    static std::mutex output;
    const std::lock_guard lock(output);
    std::fwrite(line.data(), 1, line.size(), stream);
    std::fputc('\n', stream);
    std::fflush(stream);
}

} // namespace mint（命名空间结束）
