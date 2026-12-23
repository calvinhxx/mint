#include "cli/display.h"
#include "agent/agent.h"
#include "cli/cli_options.h"
#include "cli/console.h"
#include "output/markdown.h"
#include "output/spinner.h"
#include "runtime/event.h"
#include "core/text.h"

#include <stdexcept>

#include <charconv>
#include <variant>

namespace mint {
using console::print;

namespace {

// Display only bounded numeric counts from CTest. The command exit status alone controls verification.
// 仅展示 CTest 输出中范围受限的数字，验收结果仍由命令退出状态决定。
void print_test_counts(std::string_view output) {
    constexpr std::string_view marker = "% tests passed, ";
    constexpr std::string_view separator = " tests failed out of ";
    const auto pos = output.rfind(marker);
    if (pos == output.npos) return;
    std::string_view counts = output.substr(pos + marker.size());
    counts = counts.substr(0, counts.find_first_of("\r\n"));
    const auto mid = counts.find(separator);
    if (mid == counts.npos) return;
    const auto parse = [](std::string_view digits, unsigned& value) {
        const auto end = digits.data() + digits.size();
        const auto result = std::from_chars(digits.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end;
    };
    unsigned failed{}, total{};
    if (!parse(counts.substr(0, mid), failed) || !parse(counts.substr(mid + separator.size()), total) || failed > total)
        return;
    print(stderr, "  CTest reported  total=" + std::to_string(total) + "  failed=" + std::to_string(failed) + "\n");
}

} // namespace（匿名命名空间）

Display::Display(const CliOptions& options)
    : screen_(options.tui), compact_(screen_.active()), editing_(options.editing), shell_(options.shell), delegation_(options.models.delegation),
      markdown_(std::make_unique<MarkdownWriter>()), spinner_(std::make_unique<WaitSpinner>()) {}

Display::~Display() = default;

std::string Display::mode() const {
    return shell_ ? (editing_ ? "edit+shell" : "shell") : (editing_ ? "edit" : "");
}

void Display::diff(std::string_view text) const {
    if (!screen_.page("Changes", text, true)) console::print_diff(stderr, text);
}

void Display::view(std::string_view argument) {
    if (argument == "tools") {
        if (screen_.page("Tool calls", tool_details_)) return;
        print(stderr, tool_details_.empty() ? "No recorded tool calls.\n" : tool_details_);
        return;
    }
    if (argument == "compact" || argument == "full") compact_ = argument == "compact";
    else if (!argument.empty()) throw std::runtime_error("Use /view compact, /view full or /view tools.");
    print(stderr, compact_ ? "Compact tools · /view tools to expand\n" : "Full tool output\n");
}

void Display::reset_tools() {
    hidden_ = 0;
    tool_details_.clear();
}

void Display::start_wait() {
    reset_tools();
    if (screen_.active()) screen_.activity("Working · /steer · /pause · /cancel");
    else spinner_->start();
}
void Display::stop_wait() {
    spinner_->stop();
    if (hidden_) print(stderr, "  " + std::to_string(hidden_) + " successful tool call(s) folded · /view tools\n");
}

void Display::close_thinking() {
    if (!thinking_open_) return;
    thinking_open_ = false;
    print(stderr, "\n");
}

void Display::observe(const RuntimeEvent& event) {
    const auto& data = event.data;
    if (std::holds_alternative<TurnStarted>(data)) {
        plan_changed_ = false;
        active_task_ = 0;
    } else if (const auto* request = std::get_if<InferenceStarted>(&data)) {
        if (screen_.active() && !event.subagent_id)
            screen_.activity("Model step " + std::to_string(request->step) + " · /steer · /pause · /cancel");
    } else if (const auto* retry = std::get_if<InferenceRetry>(&data)) {
        spinner_->stop();
        close_thinking();
        print(stderr, "  Retry " + std::to_string(retry->next_attempt) +
                      (retry->status ? "  HTTP " + std::to_string(retry->status) : "  connection error") +
                      "  waiting " + std::to_string(retry->delay_ms) + " ms\n");
    } else if (const auto* plan = std::get_if<PlanUpdated>(&data)) {
        plan_changed_ = true;
        active_task_ = plan->active_step;
    } else if (const auto* reads = std::get_if<ParallelReadsStarted>(&data)) {
        spinner_->stop();
        close_thinking();
        discard();
        print(stderr, "  [" + std::to_string(reads->step) + "] " +
                      std::to_string(reads->workers) + " parallel reads\n");
    } else if (const auto* group = std::get_if<ParallelSubagentsStarted>(&data)) {
        spinner_->stop();
        close_thinking();
        print(stderr, "  " + std::to_string(group->workers) + " parallel subagents\n");
    } else if (std::holds_alternative<SubagentStarted>(data)) {
        spinner_->stop();
        close_thinking();
        print(stderr, "  [subagent " + std::to_string(event.subagent_id) + "] investigating (read-only)\n");
    } else if (const auto* child = std::get_if<SubagentFinished>(&data)) {
        spinner_->stop();
        close_thinking();
        print(stderr, "  [subagent " + std::to_string(event.subagent_id) + "] requests=" +
                      std::to_string(child->requests) + " tools=" + std::to_string(child->calls) + "\n");
    }
}

void Display::thinking_delta(std::string_view text) {
    spinner_->stop();
    if (text.empty()) return;
    if (!thinking_open_) {
        thinking_open_ = true;
        console::print_styled(stderr, console::Style::Dim, "[thinking]\n");
    }
    console::print_styled(stderr, console::Style::Dim, text);
}

// A streamed message may become progress text if the same reply also calls tools.
// 同一条回复如果还请求了工具调用，已显示的增量文字就属于进度说明。
void Display::delta(std::string_view text) {
    spinner_->stop();
    close_thinking();
    preview_.append(text);
    // Hold a trailing CR in case the next delta starts with LF.
    // 暂存末尾的回车符，下一段可能以换行符开头。
    auto pending = std::string_view(preview_).substr(printed_);
    if (pending.ends_with('\r')) pending.remove_suffix(1);
    markdown_->write(stdout, pending);
    printed_ += pending.size();
}

void Display::finish(FILE* stream, std::string_view text) {
    spinner_->stop();
    close_thinking();
    if (printed_) stream = stdout;
    if (text.starts_with(std::string_view(preview_).substr(0, printed_))) {
        text.remove_prefix(printed_);
    } else {
        markdown_->flush(stdout);
        print(stdout, "\n");
        markdown_->reset();
    }
    markdown_->write(stream, text);
    markdown_->flush(stream);
    print(stream, "\n");
    reset_preview();
}

void Display::discard() {
    spinner_->stop();
    close_thinking();
    if (printed_) {
        markdown_->flush(stdout);
        print(stdout, "\n");
    }
    reset_preview();
}

void Display::reset_preview() {
    preview_.clear();
    printed_ = 0;
    markdown_->reset();
}

void Display::finish_plan(const TaskPlan& plan, bool success) const {
    if (!plan_changed_) return;
    if (!success) print(stderr, "Plan updates discarded. Applied changes remain on disk.\n");
    else if (!plan.complete()) print(stderr, plan.summary() + "  Unfinished steps remain.\n");
}

bool Display::needs_review(const ToolCall& call) const {
    return (editing_ && (call.name == "edit_file" || call.name == "create_file")) ||
           (shell_ && call.name == "run_command");
}

void Display::trace_tool(std::size_t step, const ToolCall& call) const {
    auto trace = step ? "  [" + std::to_string(step) + "] " : "  [input] ";
    if (step && call.id.empty()) trace += "[verification] ";
    if (active_task_ && call.name != "update_plan")
        trace += "[task " + std::to_string(active_task_) + "] ";
    trace += call.name;
    if (auto it = call.arguments.find("path"); it != call.arguments.end()) {
        if (auto path = std::get_if<std::string>(&it->second)) trace += " " + *path;
    }
    print(stderr, trace);
}

AgentEvents Display::events() & {
    AgentEvents events;
    events.progress = [this](const std::string& text) { finish(stderr, text); };
    events.plan_updated = [this](const TaskPlan& plan) {
        spinner_->stop();
        close_thinking();
        print(stderr, plan.render());
    };
    events.tool_started = [this](std::size_t step, const ToolCall& call) {
        discard();
        if (screen_.active()) screen_.activity("Running " + call.name);
        if (needs_review(call)) trace_tool(step, call);
    };
    events.tool_finished = [this](std::size_t step, const ToolCall& call, const ToolResult& result) {
        spinner_->stop();
        close_thinking();
        if (tool_details_.size() < 32 * 1024) {
            std::string line = "  [" + std::to_string(step) + "] " + truncate_utf8(clean_output(call.name), 96);
            if (auto path = call.arguments.find("path"); path != call.arguments.end())
                if (const auto* value = std::get_if<std::string>(&path->second))
                    line += " " + truncate_utf8(clean_output(*value), 160);
            line += result.failed ? " · failed" : result.reused ? " · reused" : " · ok";
            if (result.duration) line += " · " + std::to_string(result.duration->count() / 1000) + " ms";
            tool_details_ += line + "\n";
        }
        if (compact_ && !result.failed && !needs_review(call)) {
            ++hidden_;
            return;
        }
        if (!needs_review(call)) trace_tool(step, call);
        if (delegation_ && call.name == "delegate_task" && result.failed) {
            print(stderr, "  Skipped. " + result.output + "\n");
        } else if (call.name == "update_plan" && result.failed) {
            print(stderr, "  Plan unchanged. " + result.output + "\n");
        } else if (shell_ && call.name == "run_command") {
            // Print the local status line only. Program output is untrusted.
            // 仅显示本地生成的状态行。程序输出不可信。
            print(stderr, "  " + result.output.substr(0, result.output.find('\n')) + "\n");
            if (call.id.empty()) print_test_counts(result.output);
        } else if (editing_ && (call.name == "edit_file" || call.name == "create_file")) {
            print(stderr, result.failed ? "  Not applied. " + result.output + "\n" : "  " + result.output + "\n");
        } else {
            print(stderr, result.failed ? "  failed\n" : result.reused ? "  reused\n" : "  ok\n");
        }
    };
    return events;
}

} // namespace mint（命名空间结束）
