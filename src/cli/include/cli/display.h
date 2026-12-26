#pragma once

#include "cli/console.h"
#include "core/tool.h"

#include <cstddef>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace mint {

struct AgentEvents;
struct BudgetLimits;
struct CliOptions;
struct ConversationState;
struct ContextReport;
class MarkdownWriter;
struct ModelCatalog;
struct ModelRouteInfo;
struct RuntimeEvent;
struct RunUsage;
class TaskPlan;
struct ToolCall;
struct TurnTrace;
struct TurnUsage;
class WaitSpinner;

// The CLI passes this display's callbacks only for the duration of one turn.
// 命令行仅在本轮执行期间传递当前显示器的回调。
class Display {
public:
    explicit Display(const CliOptions& options);
    ~Display();
    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    AgentEvents events() &;
    // Query live edit/shell capabilities so runtime /permissions toggles stay reflected.
    // 查询实时编辑/命令权限状态，使运行期 /permissions 切换立即生效。
    void set_capability_query(std::function<bool(std::string_view)> query);
    std::string mode() const;
    ChatScreen& screen() noexcept { return screen_; }
    void diff(std::string_view text) const;
    void view(std::string_view argument);
    void reset_tools();
    void start_wait();
    void stop_wait();
    void observe(const RuntimeEvent& event);
    // Forward bounded live command output lines to the TUI status row without polluting stdout.
    // 将受限的实时命令输出行同步到全屏状态栏，不污染标准输出。
    void command_output(std::string_view chunk);
    void delta(std::string_view text);
    void thinking_delta(std::string_view text);
    void finish(FILE* stream, std::string_view text);
    void discard();
    void finish_plan(const TaskPlan& plan, bool success) const;

private:
    void reset_preview();
    void close_thinking();
    bool needs_review(const ToolCall& call) const;
    void trace_tool(std::size_t step, const ToolCall& call) const;

    ChatScreen screen_;
    bool compact_ = false;
    std::string tool_details_;
    std::size_t hidden_ = 0;
    bool editing_;
    bool shell_;
    std::function<bool(std::string_view)> capability_enabled_;
    bool delegation_;
    bool worker_edits_ = false;
    bool plan_changed_ = false;
    bool thinking_open_ = false;
    std::size_t active_task_ = 0;
    std::string preview_;
    std::size_t printed_ = 0;
    std::map<std::string, ToolAccess> tool_access_{};
    std::unique_ptr<MarkdownWriter> markdown_;
    std::unique_ptr<WaitSpinner> spinner_;
};

std::string format_usage(const TurnUsage& usage, std::size_t max_steps);
std::string format_run_usage(const RunUsage& run);
std::string format_budget(const RunUsage& run, const BudgetLimits& limits, std::size_t max_steps);
std::string format_catalog(const ModelCatalog& catalog);
std::string format_models(std::span<const ModelRouteInfo> routes);
std::string format_context(const ContextReport& report);
std::string format_markdown(const ConversationState& state, std::string_view model);
std::string format_task_progress(const ConversationState& state);
std::string format_trace(const TurnTrace& trace, bool summary_only = false);

} // namespace mint（命名空间结束）
