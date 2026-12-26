#pragma once

#include "agent/backend.h"
#include "agent/agent_config.h"
#include "agent/task_board.h"
#include "core/agent_profile.h"
#include "core/model.h"
#include "core/session.h"
#include "tools/tool_registry.h"

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct AgentEvents {
    std::function<void(const std::string&)> progress{};
    std::function<void(std::size_t step, const ToolCall&)> tool_started{};
    std::function<void(std::size_t step, const ToolCall&, const ToolResult&)> tool_finished{};
    std::function<void(const TaskPlan&)> plan_updated{};
    std::function<void(std::size_t step, std::size_t workers)> parallel_started{};
    std::function<void()> parallel_subagents_started{};
    std::function<void(std::size_t id)> subagent_started{};
    std::function<void(std::size_t id, std::size_t requests, std::size_t calls)> subagent_finished{};
    std::function<void(std::uint64_t)> action_attempted{};
    // Labeled text appended to the user's prompt, delivered on the parent thread only.
    // 追加至用户提问的带标签文本，仅在主线程投递。
    std::function<void(std::string_view)> guidance_received{};
    // Persist worker transitions on the parent thread, even when siblings are still running.
    // 即使其他子任务仍在执行，也只在主线程保存工作状态变化。
    std::function<void(const std::vector<WorkerProgress>&)> workers_updated{};
    std::function<void(std::size_t files, bool verified)> worker_merge_accepted{};
};

enum class TaskMode { Run, Plan, Approve, Continue };

struct TaskStalled : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// An approved, host-bound read. No callable is published to the model.
// 宿主已经批准并绑定了读取目标。模型不会获得该调用权限。
struct InputRead {
    ToolCall call;
    std::function<std::string(const std::function<bool()>&)> read;
};

// Structured interactive clarification prompt issued by the model via ask_user.
// 模型通过 ask_user 工具向用户发起的结构化澄清提问。
struct UserQuestion {
    std::string question;
    std::vector<std::string> options;
};

struct TurnOptions {
    std::function<void(std::string_view)> text_delta{};
    std::function<void(std::string_view)> thinking_delta{};
    ReasoningEffort reasoning_effort = ReasoningEffort::Default;
    std::function<bool()> cancelled{};
    // One snapshot shared by the parent and native workers for this question.
    // 同一次提问的主代理与原生子代理共用一个项目规则快照。
    std::string project_instructions{};
    // Limit replay only. Zero also leaves the previous plan out of this request.
    // 仅限制历史回放，零值也会从本轮请求中排除上次计划。
    std::size_t history_limit = Session::max_exchanges;
    // Workers share the initial chain and resolver, then collect their own path-specific rules.
    // 子代理共享初始规则链和解析器，再分别收集与各自访问路径相关的规则。
    ProjectRules project_rules{};
    ProjectResolver resolve_project{};
    // Gate dynamically toggleable built-in write and shell/job tools per turn.
    // 按轮次控制可动态切换的内置写入工具与命令/后台任务工具是否向模型暴露。
    bool allow_write_tools = true;
    bool allow_command_tools = true;
    bool include_summary = true;
    // Explicit opt-in to model-generated memory. Local excerpts are always kept separately.
    // 显式开启模型语义摘要，本地摘录始终单独保留。
    bool semantic_summary = false;
    // Optional skill guidance, pre-tool hook, and live task coordination board for the parent turn.
    // 主代理轮次可选的技能指令、工具前置钩子和任务协调看板。
    std::string skill_instructions{};
    std::string skill_catalog{};
    std::function<std::string(std::string_view)> load_skill{};
    std::function<std::optional<std::string>(const ToolCall&)> pre_tool{};
    std::function<void(const ToolCall&, const ToolResult&)> post_tool{};
    std::shared_ptr<TaskBoard> task_board{};
    // Optional stop hook, custom agent profiles, and pre-turn hook note for the parent turn.
    // 主代理轮次可选的停止钩子、自定义代理配置及前置钩子提示消息。
    std::function<HookDecision(std::string_view draft_answer)> stop_hook{};
    std::size_t stop_hook_attempts = 1;
    std::vector<AgentProfile> agent_profiles{};
    std::optional<AgentProfile> active_agent{};
    std::string hook_system_message{};
    // Validate a draft before adding either the answer or its plan to the session.
    // 在将回答及其计划写入会话前，先校验候选回答。
    std::function<std::optional<std::string>(std::string_view)> validate_output{};
    std::size_t output_repair_attempts = 0;
    std::vector<Attachment> attachments{};
    std::string output_schema_json{};
    TaskMode mode = TaskMode::Run;
    // Preserve the user's text before file mentions expand. An empty override disables recovery.
    // 在展开文件引用之前保留用户输入，显式空字符串关闭任务恢复。
    std::optional<std::string> recovery_prompt{};
    // Called only on the parent thread between batches, after all workers have joined.
    // 仅在工作线程全部结束后，由主线程在批次之间调用。
    std::function<std::optional<std::size_t>()> request_estimate{};

    std::function<void(InferenceRetry, std::size_t, bool)> on_retry{};
    // A cooperative pause point on the parent thread, outside live requests and tool execution.
    // 主线程上的协作暂停点，位于请求和工具执行之外。
    std::function<void()> before_action{};
    std::vector<InputRead> input_reads{};
    // Consume queued user guidance at a parent action boundary. Empty means no change.
    // 在主代理动作之间读取并移除排队的用户指引。空字符串表示没有新指引。
    std::function<std::string()> take_guidance{};
    // Optional interactive user-clarification callback bound only in interactive TTY chat.
    // 可选的交互式用户澄清回调，仅在交互式 TTY 会话中绑定。
    std::function<std::string(const UserQuestion&, const std::function<bool()>&)> ask_user{};
    bool durable = false;

    std::size_t step_limit(std::size_t configured) const noexcept {
        if (active_agent && active_agent->max_steps && *active_agent->max_steps < configured)
            return *active_agent->max_steps;
        return configured;
    }

    bool plan_only(const Session& session) const {
        if (mode == TaskMode::Approve) return false;
        return mode == TaskMode::Plan || session.awaiting_approval() ||
               (mode == TaskMode::Continue && session.paused() && session.paused()->plan_only);
    }
};

class Agent {
public:
    Agent(ToolRegistry tools, Model model, AgentEvents events = {}, AgentConfig config = {},
          AgentBackends backends = {});
    const AgentConfig& config() const { return config_; }
    bool external_backend(std::size_t id) const;
    std::string ask(Session& session, std::string question, const TurnOptions& options = {}) const;
    // Replace all default observers for this call only. Child agents keep their own observers.
    // 仅在本次调用中替换全部默认观察者。子代理保留自己的观察者。
    std::string ask(Session& session, std::string question, const TurnOptions& options,
                    const AgentEvents& events) const;

private:
    const AgentBackend* backend_for(std::size_t id) const;
    bool can_pair() const;
    void preflight_backends(const std::function<bool()>& cancelled) const;
    void investigate(const AgentTask& task, const TurnOptions& options, AgentReport& report,
                     WorkerEdits* edits, std::vector<ToolCall>& staged, const AgentProfile* profile) const;
    struct Execution;
    struct Counts {
        std::size_t request_limit = 0;
        std::size_t requests = 0;
        std::size_t calls = 0;
        std::size_t children = 0;
        bool repairing = false;
        std::unique_ptr<WorkerEdits> edits{};
        std::vector<ToolCall> staged{};
        bool rejected = false;

        std::size_t remaining_steps() const noexcept {
            return requests < request_limit ? request_limit - requests : 0;
        }
    };

    std::string run(Session& session, std::string question, const TurnOptions& options, const AgentEvents& events,
                    Counts& counts, std::size_t child_id, bool parallel,
                    std::size_t group_start = 0, std::size_t group_size = 1, std::size_t slot = 0) const;
    std::string verify(const Turn& turn, const TurnOptions& options, const AgentEvents& events,
                       Counts& counts, ToolRegistry::TurnCache& cache, TaskPlan* plan) const;
    static const ToolSpec& delegation_tool(bool durable = false, bool editing = false);
    std::vector<ToolResult> delegate(std::span<const ToolCall> pending, Counts& counts,
                                    const AgentEvents& events, const TurnOptions& options,
                                    const std::function<void(const ToolCall&)>& start,
                                    std::vector<WorkerProgress>& workers) const;

    ToolRegistry tools_;
    Model model_;
    AgentEvents events_;
    AgentConfig config_;
    AgentBackends backends_;
    bool can_batch_reads_ = false;
};

} // namespace mint（命名空间结束）
