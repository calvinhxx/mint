#pragma once

#include "agent/agent.h"

#include <optional>

namespace mint {

// One worker owns its active rules. Parallel reads publish discoveries in tool-call order.
// 每个代理独立维护生效规则，并行读取的发现按工具调用顺序发布。
class ProjectContext {
public:
    ProjectContext(Turn& turn, const TurnOptions& options);
    void prepare_request();
    void after_read(const ToolCall& call);
    std::optional<ToolResult> before_write(const ToolCall& call);

private:
    const ToolSpec* target(const ToolCall& call, ToolAccess access) const;
    bool include(const ProjectRules& chain);

    Turn& turn_;
    const ProjectResolver& resolve_;
    std::size_t bytes_ = 0;
    std::size_t delivered_ = 0;
    bool root_delivered_ = false;
    bool explained_ = false;
};

} // namespace mint（命名空间结束）
