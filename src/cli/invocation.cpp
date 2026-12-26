#include "cli/invocation.h"
#include "cli/conversation.h"
#include "cli/cli_options.h"
#include "cli/console.h"
#include "cli/display.h"
#include "cli/json_events.h"
#include "core/cancellation.h"
#include "runtime/agent_runtime.h"
#include "slash_commands.h"

#include <chrono>
#include <random>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {
using Kind = ConversationInput::Kind;
using console::print;
constexpr auto names_only = "No tracked diff to review. Untracked files are listed by name only. "
                            "Use --review preview or ask about a file with @path.";

GitReviewSnapshot read_review(const WorkspaceHost& host, std::string_view base) {
    if (!host.workspace.git_review) throw std::runtime_error("Git review is unavailable.");
    console::TurnInterrupt guard;
    auto review = host.workspace.git_review(base, console::TurnInterrupt::cancelled);
    check_cancelled(console::TurnInterrupt::cancelled);
    return review;
}

bool submit(Conversation& chat, ConversationInput input, bool json, bool stream) {
    const bool expand = input.kind == Kind::Question;
    return json ? chat.ask_json(std::move(input.prompt), stream, expand)
                : chat.ask(std::move(input.prompt), stream, expand);
}
} // namespace（匿名命名空间）

std::string automatic_session_name() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return "auto-" + std::to_string(std::chrono::duration_cast<std::chrono::seconds>(now).count()) +
           "-" + std::to_string(std::random_device{}());
}

ConversationInput read_conversation_input(CliOptions& cli, const WorkspaceHost& host) {
    if (cli.action == CliAction::Serve) return {Kind::Serve};
    if (cli.continue_task) return {Kind::Question};
    if (cli.action == CliAction::Review) {
        const auto review = read_review(host, cli.review_base.value_or(""));
        if (!review.empty() && !review.names_only()) return {Kind::Review, build_review_prompt(review)};
        const auto message = review.names_only() ? names_only : "No changes to review.";
        if (cli.output_schema) throw std::runtime_error(message);
        return {Kind::NoChanges, message};
    }
    if (!cli.question && console::is_terminal()) {
        if (cli.json) throw std::runtime_error("--json requires a question or piped stdin.");
        if (cli.output_schema)
            throw std::runtime_error("--output-schema requires a question, stdin prompt or --review.");
        return {Kind::Chat};
    }
    ConversationInput input{Kind::Question};
    if (cli.question) {
        input.prompt = std::move(*cli.question);
        // Only the positional prompt may request file or URL reads when stdin supplies extra context.
        // 管道补充材料时，仅允许位置提示词触发文件或网址读取。
        if (!console::is_terminal()) {
            std::string piped;
            console::read_input(piped);
            if (piped.find_first_not_of(" \t\r\n") != piped.npos) {
                input.direct_bytes = input.prompt.size();
                input.prompt.append(ConversationInput::piped_header).append(piped);
                if (input.prompt.size() > console::max_input) throw std::runtime_error("Input exceeds 1 MiB");
            }
        }
    } else {
        console::read_input(input.prompt);
    }
    if (input.prompt.find_first_not_of(" \t\r\n") == input.prompt.npos)
        throw std::runtime_error("Empty prompt. Run 'mint --help' for usage.");
    return input;
}

int run_conversation(AgentRuntime& runtime, ModelService& registry, CliOptions cli,
                     ProjectSource project, WorkspaceHost host, ConversationInput input) {
    Display display(cli);
    if (host.permissions.capability_enabled)
        display.set_capability_query(host.permissions.capability_enabled);
    // Unbind the command output sink before Display is destroyed.
    // 在 Display 析构前解绑命令输出接收器，避免悬垂引用。
    struct CommandOutputGuard {
        std::shared_ptr<std::function<void(std::string_view)>> sink;
        ~CommandOutputGuard() {
            if (sink) *sink = {};
        }
    } output_guard{host.workspace.command_output_sink};
    if (output_guard.sink) {
        *output_guard.sink = [&display](std::string_view chunk) { display.command_output(chunk); };
    }
    Conversation chat(runtime, display, registry, std::move(cli.models), cli.trace, std::move(project),
                      cli.semantic_summary, std::move(host));
    chat.set_skills(std::move(cli.skills));
    if (cli.agent) chat.set_agent(*cli.agent);
    chat.set_durable(cli.durable);
    chat.set_plan_mode(cli.plan_only);
    if (cli.reasoning_effort) {
        if (const auto effort = parse_reasoning_effort(*cli.reasoning_effort))
            chat.set_reasoning_effort(*effort);
    }
    chat.set_show_thinking(cli.show_thinking);
    if (!cli.session.empty()) chat.open(cli.session, !cli.resume, cli.json || cli.action == CliAction::Serve);
    chat.set_attachments(std::move(input.attachments));
    chat.set_direct_prompt_bytes(input.direct_bytes);
    if (input.kind == Kind::Serve) return chat.serve();
    if (cli.continue_task) return chat.continue_task(cli.stream, cli.json) ? 0 : 1;
    if (input.kind == Kind::Chat) return chat.chat();
    if (input.kind == Kind::NoChanges) {
        TurnResult result;
        result.status = TurnStatus::Completed;
        result.answer = input.prompt.empty() ? "No changes to review." : std::move(input.prompt);
        if (cli.json) write_json_line(stdout, format_json_result(
            result, std::nullopt, runtime.run_usage(), runtime.models().primary().model));
        else print(stdout, result.answer + "\n");
        return 0;
    }
    return submit(chat, std::move(input), cli.json, cli.stream) ? 0 : 1;
}

void Conversation::review_command(std::string_view argument, bool stream) {
    const auto [first, rest] = split_command(argument);
    const bool preview = first == "preview";
    if (durable_ && !preview)
        throw std::runtime_error("Use /review preview in durable chat. Run a Git review in a separate session.");
    const auto base = preview ? rest : argument;
    if (base.find_first_of(" \t") != base.npos) throw std::runtime_error("Use /review [preview] [BASE].");
    const auto review = read_review(host_, base);
    if (preview) print(stdout, format_review_preview(review));
    else if (review.empty()) print(stderr, "No changes to review.\n");
    else if (review.names_only()) print(stderr, std::string(names_only) + "\n");
    else {
        print(stderr, "Reviewing " + review.baseline + " (" +
                      std::to_string(review.diff.size() + review.status.size()) + " bytes)\n");
        submit(*this, {Kind::Review, build_review_prompt(review)}, false, stream);
    }
}

} // namespace mint（命名空间结束）
