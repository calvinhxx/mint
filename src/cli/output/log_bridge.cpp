#include "cli/log_bridge.h"
#include "cli/cli_options.h"
#include "status_text.h"
#include "logging/log.h"

#include <chrono>
#include <string>
#include <type_traits>
#include <variant>

namespace mint {
namespace {

using std::to_string;

const char* bool_text(bool value) noexcept {
    return value ? "true" : "false";
}

const char* action_name(CliAction action) noexcept {
    switch (action) {
    case CliAction::Run: return "run";
    case CliAction::Help: return "help";
    case CliAction::Version: return "version";
    case CliAction::Instructions: return "instructions";
    case CliAction::Sessions: return "sessions";
    case CliAction::TaskStatus: return "task_status";
    case CliAction::Skills: return "skills";
    case CliAction::Agents: return "agents";
    case CliAction::Checks: return "checks";
    case CliAction::Models: return "models";
    case CliAction::ListModels: return "list_models";
    case CliAction::SyncModels: return "sync_models";
    case CliAction::Doctor: return "doctor";
    case CliAction::DoctorNetwork: return "doctor_network";
    case CliAction::Review: return "review";
    case CliAction::ReviewPreview: return "review_preview";
    case CliAction::Serve: return "serve";
    }
    return "unknown";
}

std::string format_ms(std::chrono::microseconds time) {
    const auto us = time.count() < 0 ? 0 : time.count();
    return to_string(us / 1000) + "." + to_string(1000 + us % 1000).substr(1);
}

logging::Level turn_finish_level(TurnStatus status) noexcept {
    switch (status) {
    case TurnStatus::Completed: return logging::Level::Info;
    case TurnStatus::Cancelled: return logging::Level::Warn;
    case TurnStatus::Failed:
    case TurnStatus::SaveFailed: return logging::Level::Error;
    }
    return logging::Level::Error;
}

} // namespace（匿名命名空间）

void log_startup(const CliOptions& cli) {
    MINT_LOG_INFO(std::string("[cli] startup action=") + action_name(cli.action) +
                  " edit=" + bool_text(cli.editing) + " shell=" + bool_text(cli.shell) +
                  " trace=" + bool_text(cli.trace) + " json=" + bool_text(cli.json) +
                  " stream=" + bool_text(cli.stream) + " delegate=" + bool_text(cli.models.delegation) +
                  " session=" + bool_text(!cli.session.empty()));
}

void log_runtime_event(const RuntimeEvent& event) {
    // Skip formatting entirely when logging is inactive or filtered out.
    // 日志未启用或被级别过滤时直接跳过格式化。
    if (!logging::is_initialized()) return;

    std::visit([&]<typename T>(const T& data) {
        if constexpr (std::is_same_v<T, TurnStarted>) {
            MINT_LOG_INFO("[runtime] turn_started turn=" + to_string(event.turn_id) +
                          " max_steps=" + to_string(data.max_steps) +
                          " max_calls=" + to_string(data.max_calls));
        } else if constexpr (std::is_same_v<T, TurnFinished>) {
            const auto level = turn_finish_level(data.status);
            if (!logging::should_log(level)) return;
            std::string line = "[runtime] turn_finished turn=" + to_string(event.turn_id) +
                               " status=" + turn_status_text(data.status) +
                               " elapsed_ms=" + format_ms(event.elapsed) +
                               " requests=" + to_string(data.budget.requests) +
                               " unconfirmed=" + to_string(data.budget.unconfirmed) +
                               " overrun=" + bool_text(data.budget.overrun);
            if (data.external.scheduled > 0) {
                line += " external_completed=" + to_string(data.external.completed) +
                        "/" + to_string(data.external.scheduled);
            }
            MINT_LOG_AT(level, line);
        } else if constexpr (std::is_same_v<T, InferenceStarted>) {
            MINT_LOG_DEBUG("[runtime] inference_started turn=" + to_string(event.turn_id) +
                           " agent=" + to_string(event.subagent_id) +
                           " step=" + to_string(data.step) +
                           " answer_only=" + bool_text(data.answer_only));
        } else if constexpr (std::is_same_v<T, InferenceRetry>) {
            MINT_LOG_WARN("[runtime] inference_retry turn=" + to_string(event.turn_id) +
                          " agent=" + to_string(event.subagent_id) +
                          " step=" + to_string(data.step) +
                          " next_attempt=" + to_string(data.next_attempt) +
                          " http_status=" + to_string(data.status) +
                          " delay_ms=" + to_string(data.delay_ms));
        } else if constexpr (std::is_same_v<T, InferenceFinished>) {
            const auto level =
                data.status == ExecutionStatus::Succeeded ? logging::Level::Debug : logging::Level::Warn;
            MINT_LOG_AT(level, "[runtime] inference_finished turn=" + to_string(event.turn_id) +
                                   " agent=" + to_string(event.subagent_id) +
                                   " step=" + to_string(data.step) +
                                   " status=" + execution_status_text(data.status) +
                                   " duration_ms=" + format_ms(data.duration) +
                                   " tool_calls=" + to_string(data.tool_calls));
        } else if constexpr (std::is_same_v<T, ToolStarted>) {
            MINT_LOG_DEBUG("[runtime] tool_started turn=" + to_string(event.turn_id) +
                           " step=" + to_string(data.step) +
                           " index=" + to_string(data.index) +
                           " name=" + data.name);
        } else if constexpr (std::is_same_v<T, ToolFinished>) {
            const auto level =
                data.status == ExecutionStatus::Succeeded ? logging::Level::Debug : logging::Level::Warn;
            if (!logging::should_log(level)) return;
            std::string line = "[runtime] tool_finished turn=" + to_string(event.turn_id) +
                               " step=" + to_string(data.step) +
                               " index=" + to_string(data.index) +
                               " status=" + execution_status_text(data.status) +
                               " reused=" + bool_text(data.reused);
            if (data.duration) {
                line += " duration_ms=" + format_ms(*data.duration);
            }
            MINT_LOG_AT(level, line);
        } else if constexpr (std::is_same_v<T, ParallelReadsStarted>) {
            MINT_LOG_DEBUG("[runtime] parallel_reads_started turn=" + to_string(event.turn_id) +
                           " step=" + to_string(data.step) +
                           " workers=" + to_string(data.workers));
        } else if constexpr (std::is_same_v<T, ParallelSubagentsStarted>) {
            MINT_LOG_DEBUG("[runtime] parallel_subagents_started turn=" + to_string(event.turn_id));
        } else if constexpr (std::is_same_v<T, SubagentStarted>) {
            MINT_LOG_DEBUG("[runtime] subagent_started turn=" + to_string(event.turn_id) +
                           " agent=" + to_string(event.subagent_id) +
                           " external=" + bool_text(data.external));
        } else if constexpr (std::is_same_v<T, SubagentFinished>) {
            MINT_LOG_DEBUG("[runtime] subagent_finished turn=" + to_string(event.turn_id) +
                           " agent=" + to_string(event.subagent_id) +
                           " requests=" + to_string(data.requests) +
                           " calls=" + to_string(data.calls) +
                           " external=" + bool_text(data.external));
        } else if constexpr (std::is_same_v<T, PlanUpdated>) {
            MINT_LOG_DEBUG("[runtime] plan_updated turn=" + to_string(event.turn_id) +
                           " steps=" + to_string(data.steps) +
                           " completed=" + to_string(data.completed) +
                           " blocked=" + to_string(data.blocked) +
                           " active=" + to_string(data.active_step));
        } else if constexpr (std::is_same_v<T, BudgetUpdated>) {
            const auto& snap = data.budget;
            MINT_LOG_TRACE("[runtime] budget_updated turn=" + to_string(event.turn_id) +
                           " requests=" + to_string(snap.requests) +
                           " input=" + to_string(snap.input) +
                           " cached=" + (snap.cache_complete ? to_string(snap.cached) : "na") +
                           " output=" + to_string(snap.output) +
                           " unconfirmed=" + to_string(snap.unconfirmed) +
                           " overrun=" + bool_text(snap.overrun));
        } else if constexpr (std::is_same_v<T, SemanticSummaryFinished>) {
            const auto level =
                data.status == ExecutionStatus::Succeeded ? logging::Level::Debug : logging::Level::Warn;
            MINT_LOG_AT(level, "[runtime] semantic_summary_finished turn=" + to_string(event.turn_id) +
                                   " status=" + execution_status_text(data.status) +
                                   " duration_ms=" + format_ms(data.duration) +
                                   " requests=" + to_string(data.usage.requests));
        } else {
            static_assert(!sizeof(T), "Missing log formatter for runtime event");
        }
    }, event.data);
}

} // namespace mint（命名空间结束）
