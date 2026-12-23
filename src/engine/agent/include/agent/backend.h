#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace mint {

// One isolated read-only investigation. The cancellation callback is valid only during run().
// 一次隔离的只读调查。取消回调仅在 run() 执行期间有效。
struct AgentTask {
    std::string task;
    std::size_t id;
    bool parallel;
    std::size_t max_steps;
    std::size_t max_calls;
    std::size_t max_parallel_reads;
    std::function<bool()> cancelled;
    std::size_t parallel_group_start = 0;
    std::size_t parallel_group_size = 1;
    std::size_t parallel_slot = 0;
};

struct AgentReport {
    std::string text;
    std::size_t requests = 0;
    std::size_t calls = 0;
};

// A backend owns a complete task loop. The host must enforce read-only access, the assigned
// limits and any external spending policy before doing work. Preflight must be local.
// 后端负责完整任务循环。宿主必须在执行前落实只读权限、分配的限额和外部费用策略。
// 预检只允许本地操作。
class AgentBackend {
public:
    virtual ~AgentBackend() = default;
    virtual void preflight() const {}
    virtual bool supports_parallel() const noexcept { return false; }
    virtual AgentReport run(const AgentTask& task) const = 0;
};

// Empty slots use Mint's own loop. Serial delegation reuses slot zero.
// 空槽位使用 Mint 自己的循环。串行委派复用第一个槽位。
using AgentBackends = std::array<std::shared_ptr<const AgentBackend>, 2>;

} // namespace mint（命名空间结束）
