#pragma once

#include "tools/tool_registry.h"

#include <memory>

namespace mint {

// The host creates one transaction per question. Only publish() may touch the live workspace.
// 宿主为每次提问创建独立事务。只有 publish() 可以改动真实工作区。
class WorkerEdits {
public:
    using Cancelled = std::function<bool()>;
    virtual ~WorkerEdits() = default;
    virtual ToolRegistry open(std::size_t worker) = 0;
    virtual bool created(std::size_t worker, std::string_view path) const = 0;
    virtual std::vector<std::string> paths(std::size_t worker) const = 0;
    virtual std::size_t publish(const std::function<void()>& before, const std::function<void()>& verify,
                                const Cancelled& cancelled) = 0;
};

using WorkerEditFactory = std::function<std::unique_ptr<WorkerEdits>()>;

} // namespace mint（命名空间结束）
