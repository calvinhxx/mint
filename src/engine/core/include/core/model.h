#pragma once

#include "core/message.h"
#include "core/project.h"
#include "core/reasoning.h"
#include "core/summary.h"
#include "core/tool.h"

#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct ContextLengthExceeded : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Inline binary attachment encoded for one turn without persisting into plain-text session history.
// 仅在单轮请求中内联发送的二进制附件，不写入纯文本会话历史。
struct Attachment {
    std::string filename;
    std::string mime_type;
    std::string base64_data;
    std::size_t raw_bytes = 0;
};

// A reply may include progress text and several tool calls.
// Keep one copy of the provider's replay data for the entire reply.
// 一次回复可以包含进度说明和多个工具调用。
// 整条回复只保存一份模型服务返回的回放数据。
struct ModelReply {
    std::string text;
    std::vector<ToolCall> calls;
    std::string replay;
    bool refused = false;
};

enum class FeedbackKind { None, OutputSchema, Verification, UserGuidance, StopHook };

struct Step {
    ModelReply reply;
    std::vector<ToolResult> results;
    // A rejected draft has local feedback instead of a provider tool exchange.
    // 被拒绝的草稿附带本地反馈，不伪造模型服务的工具交互。
    std::string feedback{};
    // Keep host guidance separate from the bytes returned by tools.
    // 将宿主提示与工具实际返回的内容分开。
    std::string notice{};
    // One grouped read can refer to cached results from several earlier calls.
    // 一次批量读取可以引用多个先前调用的缓存结果。
    std::vector<std::string> reused_sources{};
    // Only failed verification opens a repair window. Other feedback also replays as user text.
    // 只有验收失败才开启修复窗口。其他反馈同样以用户消息的形式回放。
    FeedbackKind feedback_kind = FeedbackKind::None;
};

// A zero status indicates a transport error before a response was available.
// 状态码为零表示传输失败，尚未获得响应。
struct InferenceRetry {
    std::size_t step;
    std::size_t next_attempt;
    long status;
    std::size_t delay_ms;
};

struct Turn {
    std::string instructions;
    std::vector<ToolSpec> tools;
    std::vector<Message> messages;
    std::vector<Step> steps;
    // Replay prior results and block new tool calls.
    // 回放已有结果，禁止发起新的工具调用。
    bool answer_only = false;
    // A delta is valid only during the callback. The reply still contains the full text.
    // 增量文本只在回调期间有效。模型回复仍保留完整文本。
    std::function<void(std::string_view)> text_delta{};
    std::function<void(std::string_view)> thinking_delta{};
    ReasoningEffort reasoning_effort = ReasoningEffort::Default;
    std::function<bool()> cancelled{};
    // During inference, invalidate a cached read whose full output left the context.
    // 推理期间，若上下文不再包含完整的读取结果，则使对应的缓存失效。
    std::function<void(std::string_view)> forget_result{};
    // Keep a prior unfinished plan outside the removable history pairs.
    // 上轮未完成的计划独立存放，避免随历史问答对一起被压缩。
    std::string previous_plan{};
    // A delegated task gets its own replay context within the parent's question.
    // 子任务在主问题的预算内使用独立的回放上下文。
    bool subagent = false;
    // IDs are consecutive within a parallel group. Every worker shares its initial budget snapshot.
    // 并发组内的启动编号连续，组内所有工作线程共用该组的初始预算快照。
    std::size_t subagent_id = 0;
    bool parallel_subagent = false;
    // Repository guidance is user-level context, separate from host instructions and history.
    // 项目指引属于用户级上下文，独立于宿主指令和对话历史。
    std::string project_instructions{};
    ProjectRules scoped_instructions{};
    // Dynamically discovered subdirectory rules append at the latest step to keep prefix caches warm.
    // 动态发现的子目录规则附加在最新步骤，避免修改历史前缀而击穿缓存。
    ProjectRules dynamic_instructions{};
    // Compact historical tool traces aligned with retained exchanges in messages.
    // 与 messages 中保留问答对对齐的精简历史工具轨迹。
    std::vector<std::vector<ToolTrace>> history_traces{};
    // Historical data is never part of the host policy or the durable project rules.
    // 对话摘录属于历史数据，不构成宿主策略或项目规则。
    ConversationSummary summary{};
    // Maintenance requests never use tools, conversation replay or a live text stream.
    // 摘要维护请求不使用工具、会话回放或实时文本流。
    bool summarizing = false;
    // Stop waiting for a cancelled sibling at first reservation without borrowing its share.
    // 首次预留时无需等待已取消的同伴，也不能借用其份额。
    std::function<bool()> sibling_cancelled{};
    // Optional multimodal attachments and native structured output schema for the parent turn.
    // 主代理轮次可选的多模态附件与原生结构化输出 Schema。
    std::vector<Attachment> attachments{};
    std::string output_schema_json{};
    std::function<void(InferenceRetry)> on_retry{};
    std::size_t parallel_group_size = 1;
    std::size_t parallel_slot = 0;
    // Check one group-local slot. A withdrawn worker cannot stand in for a different sibling.
    // 按组内槽位检查取消状态，退出的工作线程不能替其他同伴通过预留检查。
    std::function<bool(std::size_t)> slot_cancelled{};
    // Compaction may retry the first step within the same turn and budget.
    // 压缩后可能在同一轮内重试第一步，沿用本轮预算。
    bool context_compacted = false;
};

using Model = std::function<ModelReply(const Turn&)>;

} // namespace mint（命名空间结束）
