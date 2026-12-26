#include "cli/conversation.h"
#include "commands/model_controller.h"
#include "cli/console.h"
#include "cli/display.h"
#include "cli/invocation.h"
#include "core/cancellation.h"
#include "input/turn_input.h"
#include "cli/json_events.h"
#include "logging/log.h"
#include "output/status_text.h"
#include "runtime/agent_runtime.h"

#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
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
    const auto& state = runtime_.state();
    const auto& paused = state.session.paused();
    options.durable = durable_ || (options.mode == TaskMode::Continue && paused && paused->durable);
    if (options.durable) {
        if (state.name.empty()) return "Durable tasks need a named session. Use /save NAME first.";
        if (!draft_.attachments.empty()) return "Use /attach clear before continuing a durable task.";
        if (host_.extensions.validate_output) return "Resume the durable task without --output-schema.";
        if (options.mode != TaskMode::Continue && paused && paused->durable)
            return "Use /continue, /continue clear or /new before starting another durable task.";
        if (question.size() > PausedTask::max_question) return "Durable tasks require a prompt of at most 8192 UTF-8 bytes.";
    }
    if (options.plan_only(runtime_.state().session) && host_.extensions.run_hook)
        return "Plan mode requires a session without command hooks.";
    options.validate_output = host_.extensions.validate_output;
    options.output_repair_attempts = host_.extensions.validate_output ? 1 : 0;
    options.output_schema_json = host_.extensions.output_schema_json;
    options.reasoning_effort = models_->effort();
    if (host_.permissions.capability_enabled) {
        options.allow_write_tools = host_.permissions.capability_enabled("edit");
        options.allow_command_tools = host_.permissions.capability_enabled("shell");
    }
    if (history_limit_) options.history_limit = *history_limit_;
    options.include_summary = !history_limit_.has_value();
    options.semantic_summary = semantic_summary_ && options.include_summary;
    try {
        // Only expand the direct prompt. Continuations restore the boundary from the saved text.
        // 只展开用户直接输入的提示词。续跑时从保存的文本中恢复管道原文的边界。
        const auto direct_bytes = options.mode == TaskMode::Continue
            ? question.find(ConversationInput::piped_header) : std::exchange(draft_.direct_bytes, std::string::npos);
        const auto prompt = std::string_view(question).substr(0, direct_bytes);
        if ((expand_mentions || host_.permissions.serving) && options.mode != TaskMode::Continue)
            prepare_links(prompt, options);
        if (expand_mentions && host_.workspace.expand_mentions)
            question.replace(0, prompt.size(), host_.workspace.expand_mentions(prompt, options.cancelled));
        if (!active_skills_.empty() && host_.extensions.build_skill_instructions)
            options.skill_instructions = host_.extensions.build_skill_instructions(active_skills_);
        // Provide progressive skill discovery and on-demand body loading only for unactivated skills.
        // 仅在存在未激活技能时提供渐进式技能目录与按需加载回调。
        if (host_.extensions.discover_skill_catalog)
            options.skill_catalog = host_.extensions.discover_skill_catalog(active_skills_);
        if (!options.skill_catalog.empty() && host_.extensions.load_skill_text)
            options.load_skill = host_.extensions.load_skill_text;
        // Pass discovered custom agent profiles and load the active profile if selected.
        // 传递已发现的自定义代理配置，并在指定时加载当前激活的代理。
        if (host_.extensions.discover_agent_profiles)
            options.agent_profiles = host_.extensions.discover_agent_profiles();
        if (!active_agent_.empty() && host_.extensions.load_agent_profile)
            options.active_agent = host_.extensions.load_agent_profile(active_agent_);
    } catch (const std::exception& error) {
        return std::string(error.what()) + " Question not sent.";
    }
    if (host_.extensions.run_hook) {
        try {
            const auto decision = host_.extensions.run_hook("pre_turn", runtime_.models().primary().model,
                                                            runtime_.state().name, {}, {}, options.cancelled);
            if (decision.block)
                return "Blocked by pre_turn hook: " +
                       (decision.reason.empty() ? std::string("denied.") : decision.reason);
            options.hook_system_message = decision.system_message;
        } catch (const std::exception& error) {
            return std::string("pre_turn hook failed: ") + error.what();
        }
        if (host_.extensions.has_pre_tool_hook) {
            options.pre_tool = [this, cancelled = options.cancelled](const ToolCall& call) -> std::optional<std::string> {
                const auto decision = host_.extensions.run_hook("pre_tool", runtime_.models().primary().model,
                                                                runtime_.state().name, call.name,
                                                                format_tool_arguments_json(call.arguments), cancelled);
                if (!decision.block) return std::nullopt;
                return decision.reason.empty() ? std::string("blocked by pre_tool hook.") : decision.reason;
            };
        }
        if (host_.extensions.has_post_tool_hook) {
            options.post_tool = [this, output, cancelled = options.cancelled](const ToolCall& call, const ToolResult&) {
                try {
                    const auto decision = host_.extensions.run_hook("post_tool", runtime_.models().primary().model,
                                                                    runtime_.state().name, call.name,
                                                                    format_tool_arguments_json(call.arguments), cancelled);
                    if ((decision.block || !decision.reason.empty()) && output == Output::Terminal)
                        print(stderr, "mint: post_tool hook warning: " +
                                      (decision.reason.empty() ? std::string("non-zero exit.") : decision.reason) + "\n");
                } catch (const std::exception& error) {
                    if (output == Output::Terminal)
                        print(stderr, std::string("mint: post_tool hook error: ") + error.what() + "\n");
                } catch (...) {
                    if (output == Output::Terminal)
                        print(stderr, "mint: post_tool hook failed.\n");
                }
            };
        }
        if (host_.extensions.has_stop_hook) {
            options.stop_hook = [this, cancelled = options.cancelled](std::string_view draft) -> HookDecision {
                return host_.extensions.run_hook("stop", runtime_.models().primary().model,
                                                 runtime_.state().name, draft, {}, cancelled);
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
                            std::string_view request_id, std::function<bool()> cancelled,
                            bool numeric_request_id) {
    // Serve mode runs turns on a worker thread; avoid mutating the process-global SIGINT handler.
    // 服务模式在工作线程执行轮次，避免修改进程全局的 SIGINT 处理器。
    std::optional<console::TurnInterrupt> guard;
    const bool check_interrupt = !host_.permissions.serving;
    if (check_interrupt) guard.emplace();
    const bool json = output != Output::Terminal;
    const bool listen = interactive_queue_ && !json;
    TurnOptions options;
    // Bind controls to this turn's board before polling any input, including during prompt preparation.
    // 首次轮询输入前即绑定本轮看板，准备提示词时也不会误操作上一轮的任务。
    if (listen) options.task_board = std::make_shared<TaskBoard>();
    TurnInput inbox(draft_.followups, listen ? &display_.screen() : nullptr, options.task_board.get());
    const auto drop_followups = [&] {
        if (draft_.followups.empty()) return;
        draft_.followups.clear();
        print(stderr, "\nFollow-ups dropped. Review this turn before continuing.\n");
    };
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
    if (host_.extensions.validate_output || (!expand_mentions && mode != TaskMode::Approve))
        options.recovery_prompt = "";
    else if (expand_mentions && question.find('@') != question.npos)
        options.recovery_prompt = question;
    if (auto error = prepare_turn(question, options, expand_mentions, output); !error.empty()) {
        if (listen) drop_followups();
        if (output == Output::JsonRpc)
            write_json_line(stdout, format_jsonrpc_error(request_id, -32603, error, numeric_request_id));
        else if (json) write_json_line(stdout, format_json_error(error, request_id));
        else print(stderr, "mint: " + error + "\n");
        return false;
    }
    // Bind interactive ask_user only in live TTY chat outside plan mode so non-TTY/plan tool sets stay unchanged.
    // 仅在非规划模式的交互式 TTY 会话中绑定 ask_user，保持非交互与规划模式的工具集合不变。
    if (listen && !options.plan_only(runtime_.state().session)) {
        options.ask_user = [this](const UserQuestion& req, const std::function<bool()>& stop) -> std::string {
            display_.stop_wait();
            display_.discard();
            print(stderr, "\n");
            if (!req.options.empty()) {
                auto labels = req.options;
                labels.push_back("Custom response...");
                const auto picked = console::choose_menu(
                    req.question, labels, 0, "Select an option or choose Custom response");
                check_cancelled(stop);
                if (!picked) {
                    display_.start_wait();
                    return {};
                }
                if (*picked < req.options.size()) {
                    display_.start_wait();
                    return req.options[*picked];
                }
            } else {
                console::print_styled(stderr, console::Style::BoldCyan, "Question: ");
                print(stderr, req.question + "\n");
            }
            print(stderr, "Answer> ");
            std::string line;
            const bool ok = console::read_input(line);
            check_cancelled(stop);
            display_.start_wait();
            return ok ? line : std::string{};
        };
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
    if (!json) present(result);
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
    // Stream flat events, then emit the actual runtime result exactly once in the requested envelope.
    // 过程事件保持扁平格式，最后按请求的封装格式仅发送一次运行时真实结果。
    if (json) write_json_line(stdout, format_json_result(result, runtime_.last_usage(), runtime_.run_usage(),
                                runtime_.models().primary().model, request_id, output == Output::JsonRpc,
                                numeric_request_id));
    return result.status == TurnStatus::Completed;
}

void Conversation::present(const TurnResult& result) {
    if (result.answered()) {
        display_.finish(stdout, result.answer);
    } else {
        display_.discard();
        print(stderr, result.status == TurnStatus::Cancelled ? "Cancelled.\n" : "mint: " + result.error + '\n');
    }
    if (result.connection_failed) {
        print(stderr, "Check the main endpoint with /doctor network or mint --doctor network.\n");
        if (std::getenv("WSL_DISTRO_NAME")) print(stderr, wsl_proxy_hint);
    }
    if (result.task_paused)
        print(stderr, "Task paused. Inspect /continue show. /continue starts a new budgeted turn.\n");
    if (result.answered() && runtime_.state().session.awaiting_approval())
        print(stderr, "Plan ready. Review with /plan, run with /plan approve or leave with /plan off.\n");
    display_.finish_plan(runtime_.state().session.plan(), result.answered());
    if (const auto& merge = result.worker_merge; merge && merge->accepted)
        print(stderr, "Worker merge  " + std::to_string(merge->files) + " files accepted" +
                      (merge->verified ? "  verification passed\n" : "  no verification command\n"));
    if (!result.file_report.empty()) {
        print(stderr, result.file_report);
        if (host_.permissions.approve_undo && runtime_.state().name.empty() && runtime_.checkpoints() &&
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
    if (!host_.extensions.run_hook) return;
    try {
        const auto decision = host_.extensions.run_hook("post_turn", runtime_.models().primary().model,
                                                        runtime_.state().name, turn_status_text(result.status), {}, {});
        if ((decision.block || !decision.reason.empty()) && output == Output::Terminal)
            print(stderr, "mint: post_turn hook warning: " +
                          (decision.reason.empty() ? std::string("non-zero exit.") : decision.reason) + "\n");
    } catch (const std::exception& error) {
        if (output == Output::Terminal) print(stderr, std::string("mint: post_turn hook error: ") + error.what() + "\n");
    } catch (...) {
        if (output == Output::Terminal) print(stderr, "mint: post_turn hook failed.\n");
    }
}

} // namespace mint（命名空间结束）
