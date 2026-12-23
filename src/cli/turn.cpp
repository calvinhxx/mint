#include "cli/conversation.h"
#include "commands/model_controller.h"
#include "cli/console.h"
#include "cli/display.h"
#include "input/turn_input.h"
#include "cli/json_events.h"
#include "logging/log.h"
#include "output/status_text.h"
#include "runtime/agent_runtime.h"

#include <exception>
#include <functional>
#include <optional>
#include <utility>

namespace mint {
using console::print;

bool Conversation::ask(std::string question, bool stream, bool expand_mentions) {
    return run_turn(std::move(question), stream, expand_mentions, Output::Terminal,
                    planning() ? TaskMode::Plan : TaskMode::Run);
}

bool Conversation::ask_json(std::string question, bool stream, bool expand_mentions) {
    return run_turn(std::move(question), stream, expand_mentions, Output::Json,
                    planning() ? TaskMode::Plan : TaskMode::Run);
}

std::string Conversation::prepare_turn(std::string& question, TurnOptions& options, bool expand_mentions, Output output) {
    if (options.plan_only(runtime_.state().session) && host_.run_hook)
        return "Plan mode requires a session without command hooks.";
    options.validate_output = host_.validate_output;
    options.output_repair_attempts = host_.validate_output ? 1 : 0;
    options.output_schema_json = host_.output_schema_json;
    options.reasoning_effort = models_->effort();
    if (history_limit_) options.history_limit = *history_limit_;
    options.include_summary = !history_limit_.has_value();
    options.semantic_summary = semantic_summary_ && options.include_summary;
    try {
        // Only inspect freshly typed prompts, before expanding mentions, reviews or project files.
        // 只解析用户本次直接提交的提示词，在展开引用、审查内容和项目文件之前完成。
        if ((expand_mentions || host_.serving) && options.mode != TaskMode::Continue)
            prepare_links(question, options);
        if (expand_mentions && host_.expand_mentions)
            question = host_.expand_mentions(question, options.cancelled);
        if (!active_skills_.empty() && host_.build_skill_instructions)
            options.skill_instructions = host_.build_skill_instructions(active_skills_);
    } catch (const std::exception& error) {
        return std::string(error.what()) + " Question not sent.";
    }
    if (host_.run_hook) {
        try {
            const auto blocked = host_.run_hook("pre_turn", runtime_.models().primary().model,
                                                runtime_.state().name, {}, {}, options.cancelled);
            if (blocked) return "Blocked by pre_turn hook: " + *blocked;
        } catch (const std::exception& error) {
            return std::string("pre_turn hook failed: ") + error.what();
        }
        if (host_.has_pre_tool_hook) {
            options.pre_tool = [this, cancelled = options.cancelled](const ToolCall& call) {
                return host_.run_hook("pre_tool", runtime_.models().primary().model,
                                      runtime_.state().name, call.name,
                                      format_tool_arguments_json(call.arguments), cancelled);
            };
        }
        if (host_.has_post_tool_hook) {
            options.post_tool = [this, output, cancelled = options.cancelled](const ToolCall& call, const ToolResult&) {
                try {
                    const auto warning = host_.run_hook("post_tool", runtime_.models().primary().model,
                                                        runtime_.state().name, call.name,
                                                        format_tool_arguments_json(call.arguments), cancelled);
                    if (warning && output == Output::Terminal)
                        print(stderr, "mint: post_tool hook warning: " + *warning + "\n");
                } catch (const std::exception& error) {
                    if (output == Output::Terminal)
                        print(stderr, std::string("mint: post_tool hook error: ") + error.what() + "\n");
                } catch (...) {
                    if (output == Output::Terminal)
                        print(stderr, "mint: post_tool hook failed.\n");
                }
            };
        }
    }
    if (project_.enabled && project_.start) {
        try {
            options.resolve_project = project_.start();
            options.project_rules = options.resolve_project(project_.scope, false);
        } catch (const std::exception& error) {
            MINT_LOG_WARN("[cli] project_instructions_failed");
            auto message = std::string(error.what()) + " Question not sent.";
            if (output == Output::Terminal) message += " Fix the file or use /instructions off or --no-project-instructions.";
            return message;
        }
    }
    return {};
}

bool Conversation::run_turn(std::string question, bool stream, bool expand_mentions, Output output, TaskMode mode,
                            std::string_view request_id, std::function<bool()> cancelled) {
    // Serve mode runs turns on a worker thread; avoid mutating the process-global SIGINT handler.
    // 服务模式在工作线程执行轮次，避免修改进程全局的 SIGINT 处理器。
    std::optional<console::TurnInterrupt> guard;
    const bool check_interrupt = !host_.serving;
    if (check_interrupt) guard.emplace();
    const bool json = output == Output::Json;
    TurnInput inbox(draft_.followups);
    const bool listen = interactive_queue_ && !json;
    const auto drop_followups = [&] {
        if (draft_.followups.empty()) return;
        draft_.followups.clear();
        print(stderr, "\nFollow-ups dropped. Review this turn before continuing.\n");
    };
    TurnOptions options;
    options.cancelled = [check_interrupt, stop = std::move(cancelled), listen, &inbox] {
        return (check_interrupt && console::TurnInterrupt::cancelled()) || (stop && stop()) ||
               (listen && inbox.poll());
    };
    if (listen) {
        options.before_action = [&inbox] { inbox.before_action(); };
        options.take_guidance = [this, &inbox] {
            auto update = inbox.take_guidance();
            if (!update.empty()) {
                display_.discard();
                print(stderr, "\nApplying guidance to the current turn.\n");
            }
            return update;
        };
    }
    options.mode = mode;
    if (host_.validate_output || (!expand_mentions && mode != TaskMode::Approve))
        options.recovery_prompt = "";
    else if (expand_mentions && question.find('@') != question.npos)
        options.recovery_prompt = question;
    if (auto error = prepare_turn(question, options, expand_mentions, output); !error.empty()) {
        if (listen) drop_followups();
        if (json) write_json_line(stdout, format_json_error(error, request_id));
        else print(stderr, "mint: " + error + "\n");
        return false;
    }

    // Consume only after local validation. Failed mentions and hooks can be corrected in place.
    // 本地校验通过后才消耗草稿，引用或钩子失败后可直接修正。
    if (expand_mentions && mode != TaskMode::Continue && !draft_.feedback.empty()) {
        const auto notes = "\n\nReview notes (recheck current file contents)\n" + draft_.feedback;
        question += notes;
        // Review notes are literal. A recovery must never expand mentions inside feedback.
        // 审阅意见按原文处理，恢复任务时不能展开其中的文件引用。
        options.recovery_prompt = "";
        draft_.feedback.clear();
    }
    options.attachments = std::exchange(draft_.attachments, {});
    if (!json) {
        for (const auto& rule : options.project_rules)
            if (!rule.text.empty())
                print(stderr, "Project  " + rule.path + "  " + std::to_string(rule.text.size()) + " bytes\n");
    }
    if (stream) options.text_delta = [this, json, request_id](std::string_view text) {
        if (json) write_json_line(stdout, format_json_delta(text, request_id));
        else display_.delta(text);
    };
    if (show_thinking_ && (stream || json)) options.thinking_delta = [this, json, request_id](std::string_view text) {
        if (json) write_json_line(stdout, format_json_thinking_delta(text, request_id));
        else display_.thinking_delta(text);
    };
    const auto screen = runtime_.subscribe([this, json, request_id](const RuntimeEvent& event) {
        if (json) write_json_line(stdout, format_json_event(event, request_id));
        else display_.observe(event);
    });
    const auto capture = runtime_.subscribe(std::ref(traces_));
    if (!json) display_.start_wait();
    auto result = runtime_.ask(std::move(question), options, json ? AgentEvents{} : display_.events());
    if (!json) display_.stop_wait();
    if (listen && (inbox.poll(true) || result.status != TurnStatus::Completed ||
                   runtime_.state().requires_resume || runtime_.state().session.awaiting_approval())) {
        drop_followups();
    }
    if (json) {
        write_json_line(stdout, format_json_result(result, runtime_.last_usage(), runtime_.run_usage(),
                                                   runtime_.models().primary().model, request_id));
    } else present(result);
    if (show_trace_) trace_command({});
    post_turn(result, output);
    if (listen && !draft_.followups.empty()) {
        try {
            inbox.before_action();
        } catch (const Cancelled&) {
            drop_followups();
        }
    }
    if (listen && inbox.pending_guidance())
        print(stderr, "The turn ended before guidance could be applied. Send it as a new prompt.\n");
    return result.status == TurnStatus::Completed;
}

void Conversation::present(const TurnResult& result) {
    if (result.answered()) {
        display_.finish(stdout, result.answer);
    } else {
        display_.discard();
        print(stderr, result.status == TurnStatus::Cancelled ? "Cancelled.\n" : "mint: " + result.error + '\n');
    }
    if (result.connection_failed)
        print(stderr, "Check the main endpoint with /doctor network or mint --doctor network.\n");
    if (result.task_paused)
        print(stderr, "Task paused. Inspect /continue show. /continue starts a new budgeted turn.\n");
    if (result.answered() && runtime_.state().session.awaiting_approval())
        print(stderr, "Plan ready. Review with /plan, run with /plan approve or leave with /plan off.\n");
    display_.finish_plan(runtime_.state().session.plan(), result.answered());
    if (!result.file_report.empty()) {
        print(stderr, result.file_report);
        if (host_.approve_undo && runtime_.state().name.empty() && runtime_.checkpoints() &&
            !runtime_.checkpoints()->empty())
            print(stderr, "Checkpoints are in memory. /save NAME stores file snapshots locally in plain text.\n");
    }
    usage(false);
    if (runtime_.state().requires_resume)
        print(stderr, "Session sync uncertain. Run /resume " + runtime_.state().name + " before continuing.\n");
    else if (result.status == TurnStatus::SaveFailed)
        print(stderr, "Answer received but not saved. " + result.error +
                      "\nAutosave off. In chat, use /save with a new name.\n");
}

void Conversation::post_turn(const TurnResult& result, Output output) const {
    if (!host_.run_hook) return;
    try {
        const auto warning = host_.run_hook("post_turn", runtime_.models().primary().model,
                                            runtime_.state().name, turn_status_text(result.status), {}, {});
        if (warning && output == Output::Terminal) print(stderr, "mint: post_turn hook warning: " + *warning + "\n");
    } catch (const std::exception& error) {
        if (output == Output::Terminal) print(stderr, std::string("mint: post_turn hook error: ") + error.what() + "\n");
    } catch (...) {
        if (output == Output::Terminal) print(stderr, "mint: post_turn hook failed.\n");
    }
}

} // namespace mint（命名空间结束）
