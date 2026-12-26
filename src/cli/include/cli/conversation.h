#pragma once

#include "core/model.h"
#include "inference/model_options.h"
#include "cli/host.h"
#include "runtime/execution_trace.h"

#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

class AgentRuntime;
class Display;
class ModelService;
class ModelController;
struct TurnOptions;
struct TurnResult;
enum class TaskMode;

class Conversation {
public:
    Conversation(AgentRuntime& runtime, Display& display, ModelService& registry, ModelOptions options,
                 bool show_trace = false, ProjectSource project = {}, bool semantic_summary = false,
                 WorkspaceHost host = {});
    ~Conversation();
    void open(const std::string& name, bool allow_new, bool quiet = false);
    void set_skills(std::vector<std::string> skills);
    void set_agent(std::string name);
    void set_plan_mode(bool enabled) { plan_only_ = enabled; }
    void set_durable(bool enabled) { durable_ = enabled; }
    void set_reasoning_effort(ReasoningEffort effort);
    void set_show_thinking(bool enabled) { show_thinking_ = enabled; }
    void set_attachments(std::vector<Attachment> attachments) { draft_.attachments = std::move(attachments); }
    void set_direct_prompt_bytes(std::size_t bytes) { draft_.direct_bytes = bytes; }
    bool continue_task(bool stream, bool json = false);
    bool ask(std::string question, bool stream = false, bool expand_mentions = true);
    bool ask_json(std::string question, bool stream = false, bool expand_mentions = true);
    int chat();
    int serve();

private:
    enum class Output { Terminal, Json, JsonRpc };
    bool planning() const;
    PermissionSnapshot permissions() const;
    std::string mode_label() const;
    bool run_turn(std::string question, bool stream, bool expand_mentions, Output output, TaskMode mode,
                  std::string_view request_id = {}, std::function<bool()> cancelled = {},
                  bool numeric_request_id = false);
    std::string prepare_turn(std::string& question, TurnOptions& options, bool expand_mentions, Output output);
    void prepare_links(std::string_view prompt, TurnOptions& options);
    std::string web_status() const;
    void present(const TurnResult& result);
    void post_turn(const TurnResult& result, Output output) const;

    enum class CommandEffect { Next, ClearHistory, Exit };
    CommandEffect dispatch_command(std::string_view command, bool& stream);
    void session_command(std::string_view verb, std::string_view argument);
    std::vector<std::pair<std::string, std::string>> recent_entries() const;
    CommandEffect resume_command(std::string_view name);
    void plan_command(std::string_view argument, bool stream);
    void continue_command(std::string_view argument, bool stream);
    void skill_command(std::string_view argument);
    void agent_command(std::string_view argument);
    void attach_command(std::string_view argument);
    void paste_command();
    void edit_prompt_command(std::string_view initial);
    void jobs_command(std::string_view argument) const;
    void review_command(std::string_view argument, bool stream);
    void reset_session_views();
    void reset_grants();
    void settings_command(std::string_view verb, std::string_view argument);
    void instructions_command(std::string_view argument);
    void context_command(std::string_view argument);
    void show_summary(bool preview = false) const;
    void trace_command(std::string_view argument);
    void changes_command(std::string_view argument);
    CommandEffect timeline_command(std::string_view argument);
    void rewind_command(std::string_view argument);
    void preview_command(std::string_view argument);
    void checkpoint_command(std::string_view verb, std::string_view argument);
    void history() const;
    void usage(bool requested) const;
    void show_status(bool detailed) const;

    AgentRuntime& runtime_;
    Display& display_;
    bool show_trace_;
    bool plan_only_ = false;
    bool durable_ = false;
    bool show_thinking_ = false;
    ProjectSource project_;
    bool semantic_summary_;
    WorkspaceHost host_;
    std::unique_ptr<ModelController> models_;
    std::vector<std::string> active_skills_;
    std::string active_agent_;
    struct PromptDraft {
        std::vector<Attachment> attachments;
        std::deque<std::string> followups;
        std::string feedback;
        std::size_t direct_bytes = std::string::npos;
        bool clear() {
            const bool attached = !attachments.empty();
            *this = {};
            return attached;
        }
    } draft_;
    // Even a manual six-exchange window excludes older summary text until reset.
    // 显式指定六轮窗口时也排除更早的摘要，直到恢复默认设置。
    std::optional<std::size_t> history_limit_;
    ExecutionTrace traces_;
    bool interactive_queue_ = false;
};

} // namespace mint（命名空间结束）
