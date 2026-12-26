#include "cli/display.h"
#include "agent/agent.h"
#include "cli/cli_options.h"
#include "cli/console.h"
#include "output/markdown.h"
#include "output/spinner.h"
#include "output/status_text.h"
#include "runtime/event.h"
#include "core/text.h"

#include <charconv>
#include <optional>
#include <stdexcept>
#include <variant>

namespace mint {
using console::print;

namespace {

// Leave incomplete UTF-8 and CRLF sequences for the next delta before sanitizing terminal output.
// 在清理终端输出前，将不完整的 UTF-8 字符和 CRLF 序列留到下一段增量。
std::string_view printable_prefix(std::string_view bytes) {
    if (bytes.empty()) return {};
    if (bytes.ends_with('\r')) return bytes.substr(0, bytes.size() - 1);
    auto last = bytes.size() - 1;
    while (last && bytes.size() - last < 4 && (bytes[last] & 0xc0) == 0x80) --last;
    const auto lead = static_cast<unsigned char>(bytes[last]);
    if (lead >= 0xc2 && lead <= 0xf4) {
        const auto length = lead < 0xe0 ? 2u : lead < 0xf0 ? 3u : 4u;
        if (bytes.size() - last < length) return bytes.substr(0, last);
    }
    return bytes;
}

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

std::string_view access_badge(std::optional<ToolAccess> access) noexcept {
    if (!access) return "[R]";
    switch (*access) {
    case ToolAccess::ReadOnly: return "[R]";
    case ToolAccess::Write: return "[W]";
    case ToolAccess::Execute: return "[X]";
    }
    return "[R]";
}

// Build a single-line bounded argument preview for collapsible tool cards.
// 为可折叠工具卡片生成单行受限长度的参数摘要。
std::string format_tool_args_preview(const ToolArguments& args) {
    if (args.empty()) return {};
    std::string out;
    for (const auto& [key, val] : args) {
        if (!out.empty()) out += ", ";
        out += truncate_utf8(clean_output(key), 32) + "=";
        if (const auto* str = std::get_if<std::string>(&val)) {
            auto text = clean_output(*str);
            for (auto& ch : text) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
            out += truncate_utf8(text, 80, "…");
        } else if (const auto* num = std::get_if<std::int64_t>(&val)) {
            out += std::to_string(*num);
        } else if (const auto* fp = std::get_if<double>(&val)) {
            out += std::to_string(*fp);
        } else if (const auto* flag = std::get_if<bool>(&val)) {
            out += *flag ? "true" : "false";
        } else if (std::holds_alternative<std::nullptr_t>(val)) {
            out += "null";
        } else if (std::holds_alternative<ToolBox<ToolArray>>(val)) {
            out += "[...]";
        } else if (std::holds_alternative<ToolBox<ToolObject>>(val)) {
            out += "{...}";
        } else {
            out += "?";
        }
        if (out.size() >= 200) break;
    }
    return truncate_utf8(out, 200, "…");
}

// Summarize token counts, cache hit rate, and cost for the full-screen status line.
// 为全屏状态栏生成简洁的 Token、缓存命中率与费用摘要。
std::string format_budget_activity(std::string_view prefix, const BudgetSnapshot& budget) {
    std::string summary(prefix);
    if (!summary.empty()) summary += " · ";
    summary += "in=" + std::to_string(budget.input);
    if (budget.cache_complete && budget.input) {
        const auto pct = (100 * budget.cached) / budget.input;
        summary += " cache=" + std::to_string(pct) + "%";
    }
    summary += " out=" + std::to_string(budget.output) + " · " + format_cost(budget);
    return summary;
}

} // namespace（匿名命名空间）

Display::Display(const CliOptions& options)
    : screen_(options.tui), compact_(screen_.active()), editing_(options.editing), shell_(options.shell),
      delegation_(options.models.delegation), worker_edits_(options.delegate_edit),
      markdown_(std::make_unique<MarkdownWriter>()), spinner_(std::make_unique<WaitSpinner>()) {}

Display::~Display() = default;

void Display::set_capability_query(std::function<bool(std::string_view)> query) {
    capability_enabled_ = std::move(query);
}

std::string Display::mode() const {
    const bool editing = capability_enabled_ ? capability_enabled_("edit") : editing_;
    const bool shell = capability_enabled_ ? capability_enabled_("shell") : shell_;
    return shell ? (editing ? "edit+shell" : "shell") : (editing ? "edit" : "");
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
    tool_access_.clear();
}

void Display::start_wait() {
    reset_tools();
    if (screen_.active()) screen_.activity("Working · /steer · /queue · /pause · /cancel");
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
        if (event.subagent_id) return;
        // Animate only while waiting for the model. Leave controls, tool approvals and pages undisturbed.
        // 只在等待模型时显示动画，避免干扰控制命令、工具审批和分页。
        if (screen_.active())
            screen_.activity("Model step " + std::to_string(request->step) + " · /steer · /queue · /pause · /cancel");
        else spinner_->start();
    } else if (std::holds_alternative<InferenceFinished>(data)) {
        if (!event.subagent_id) spinner_->stop();
    } else if (const auto* retry = std::get_if<InferenceRetry>(&data)) {
        spinner_->stop();
        close_thinking();
        print(stderr, "  Retry " + std::to_string(retry->next_attempt) +
                      (retry->status ? "  HTTP " + std::to_string(retry->status) : "  connection error") +
                      "  waiting " + std::to_string(retry->delay_ms) + " ms\n");
    } else if (const auto* tool = std::get_if<ToolStarted>(&data)) {
        if (!event.subagent_id) tool_access_[tool->name] = tool->access;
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
        print(stderr, "  [subagent " + std::to_string(event.subagent_id) +
                      (worker_edits_ ? "] drafting changes\n" : "] investigating (read-only)\n"));
    } else if (const auto* child = std::get_if<SubagentFinished>(&data)) {
        spinner_->stop();
        close_thinking();
        print(stderr, "  [subagent " + std::to_string(event.subagent_id) + "] requests=" +
                      std::to_string(child->requests) + " tools=" + std::to_string(child->calls) + "\n");
    } else if (const auto* budget = std::get_if<BudgetUpdated>(&data)) {
        if (!event.subagent_id && screen_.active())
            screen_.activity(format_budget_activity({}, budget->budget));
    } else if (const auto* finished = std::get_if<TurnFinished>(&data)) {
        if (!event.subagent_id && screen_.active())
            screen_.activity(format_budget_activity("Done", finished->budget));
    }
}

void Display::command_output(std::string_view chunk) {
    if (!screen_.active() || chunk.empty()) return;
    auto cleaned = clean_output(chunk);
    std::string_view view(cleaned);
    std::string_view latest;
    while (!view.empty()) {
        const auto nl = view.find('\n');
        auto line = view.substr(0, nl);
        view.remove_prefix(nl == view.npos ? view.size() : nl + 1);
        const auto first = line.find_first_not_of(" \t\r");
        if (first == line.npos) continue;
        const auto last = line.find_last_not_of(" \t\r");
        latest = line.substr(first, last - first + 1);
    }
    if (latest.empty()) return;
    std::string snippet(latest);
    for (char& ch : snippet) {
        if (ch == '\t' || ch == '\r') ch = ' ';
    }
    screen_.activity("Running command · " + truncate_utf8(snippet, 96, "…"));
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
    if (text.empty()) return;
    spinner_->stop();
    close_thinking();
    if (screen_.active() && preview_.empty()) screen_.activity("Streaming · /steer · /queue · /cancel");
    preview_.append(text);
    const auto pending = printable_prefix(std::string_view(preview_).substr(printed_));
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
    if (const auto it = tool_access_.find(call.name); it != tool_access_.end()) {
        return it->second == ToolAccess::Write || it->second == ToolAccess::Execute;
    }
    return false;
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
            const auto found = tool_access_.find(call.name);
            const auto badge = access_badge(found != tool_access_.end()
                                                ? std::optional<ToolAccess>(found->second)
                                                : std::nullopt);
            const auto status = result.failed ? "failed" : result.reused ? "reused" : "ok";
            std::string card = "┌─ [" + std::to_string(step) + "] " + std::string(badge) + " " +
                               truncate_utf8(clean_output(call.name), 96) + " · " + status;
            if (result.duration) card += " · " + std::to_string(result.duration->count() / 1000) + " ms";
            card += "\n";
            const auto args_preview = format_tool_args_preview(call.arguments);
            if (!args_preview.empty())
                card += "│  [args] " + args_preview + "\n";
            if (!result.output.empty()) {
                auto out_preview = clean_output(result.output);
                for (auto& ch : out_preview) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
                out_preview = truncate_utf8(out_preview, 240, "…");
                card += "│  [output] " + out_preview + "\n";
            }
            card += "└─\n";
            tool_details_ += card;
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
        } else if (call.name == "run_command") {
            // Print the local status line only. Program output is untrusted.
            // 仅显示本地生成的状态行。程序输出不可信。
            print(stderr, "  " + result.output.substr(0, result.output.find('\n')) + "\n");
            if (call.id.empty()) print_test_counts(result.output);
        } else if (needs_review(call)) {
            print(stderr, result.failed ? "  Not applied. " + result.output + "\n" : "  " + result.output + "\n");
        } else {
            print(stderr, result.failed ? "  failed\n" : result.reused ? "  reused\n" : "  ok\n");
        }
    };
    return events;
}

} // namespace mint（命名空间结束）
