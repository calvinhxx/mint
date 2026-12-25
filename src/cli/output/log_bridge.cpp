#include "cli/log_bridge.h"
#include "cli/cli_options.h"
#include "status_text.h"
#include "logging/log.h"

#include <chrono>
#include <string>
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

    const auto& data = event.data;
    if (const auto* started = std::get_if<TurnStarted>(&data)) {
        MINT_LOG_INFO("[runtime] turn_started turn=" + to_string(event.turn_id) +
                      " max_steps=" + to_string(started->max_steps) +
                      " max_calls=" + to_string(started->max_calls));
    } else if (const auto* finished = std::get_if<TurnFinished>(&data)) {
        const auto level = turn_finish_level(finished->status);
        if (!logging::should_log(level)) return;
        std::string line = "[runtime] turn_finished turn=" + to_string(event.turn_id) +
                           " status=" + turn_status_text(finished->status) +
                           " elapsed_ms=" + format_ms(event.elapsed) +
                           " requests=" + to_string(finished->budget.requests) +
                           " unconfirmed=" + to_string(finished->budget.unconfirmed) +
                           " overrun=" + bool_text(finished->budget.overrun);
        if (finished->external.scheduled > 0) {
            line += " external_completed=" + to_string(finished->external.completed) +
                    "/" + to_string(finished->external.scheduled);
        }
        MINT_LOG_AT(level, line);
    } else if (const auto* inf_start = std::get_if<InferenceStarted>(&data)) {
        MINT_LOG_DEBUG("[runtime] inference_started turn=" + to_string(event.turn_id) +
                       " agent=" + to_string(event.subagent_id) +
                       " step=" + to_string(inf_start->step) +
                       " answer_only=" + bool_text(inf_start->answer_only));
    } else if (const auto* inf_end = std::get_if<InferenceFinished>(&data)) {
        const auto level =
            inf_end->status == ExecutionStatus::Succeeded ? logging::Level::Debug : logging::Level::Warn;
        MINT_LOG_AT(level, "[runtime] inference_finished turn=" + to_string(event.turn_id) +
                               " agent=" + to_string(event.subagent_id) +
                               " step=" + to_string(inf_end->step) +
                               " status=" + execution_status_text(inf_end->status) +
                               " duration_ms=" + format_ms(inf_end->duration) +
                               " tool_calls=" + to_string(inf_end->tool_calls));
    } else if (const auto* tool_start = std::get_if<ToolStarted>(&data)) {
        MINT_LOG_DEBUG("[runtime] tool_started turn=" + to_string(event.turn_id) +
                       " step=" + to_string(tool_start->step) +
                       " index=" + to_string(tool_start->index) +
                       " name=" + tool_start->name);
    } else if (const auto* tool_end = std::get_if<ToolFinished>(&data)) {
        const auto level =
            tool_end->status == ExecutionStatus::Succeeded ? logging::Level::Debug : logging::Level::Warn;
        if (!logging::should_log(level)) return;
        std::string line = "[runtime] tool_finished turn=" + to_string(event.turn_id) +
                           " step=" + to_string(tool_end->step) +
                           " index=" + to_string(tool_end->index) +
                           " status=" + execution_status_text(tool_end->status) +
                           " reused=" + bool_text(tool_end->reused);
        if (tool_end->duration) {
            line += " duration_ms=" + format_ms(*tool_end->duration);
        }
        MINT_LOG_AT(level, line);
    } else if (const auto* reads = std::get_if<ParallelReadsStarted>(&data)) {
        MINT_LOG_DEBUG("[runtime] parallel_reads_started turn=" + to_string(event.turn_id) +
                       " step=" + to_string(reads->step) +
                       " workers=" + to_string(reads->workers));
    } else if (std::holds_alternative<ParallelSubagentsStarted>(data)) {
        MINT_LOG_DEBUG("[runtime] parallel_subagents_started turn=" + to_string(event.turn_id));
    } else if (const auto* sub_start = std::get_if<SubagentStarted>(&data)) {
        MINT_LOG_DEBUG("[runtime] subagent_started turn=" + to_string(event.turn_id) +
                       " agent=" + to_string(event.subagent_id) +
                       " external=" + bool_text(sub_start->external));
    } else if (const auto* sub_end = std::get_if<SubagentFinished>(&data)) {
        MINT_LOG_DEBUG("[runtime] subagent_finished turn=" + to_string(event.turn_id) +
                       " agent=" + to_string(event.subagent_id) +
                       " requests=" + to_string(sub_end->requests) +
                       " calls=" + to_string(sub_end->calls) +
                       " external=" + bool_text(sub_end->external));
    } else if (const auto* plan = std::get_if<PlanUpdated>(&data)) {
        MINT_LOG_DEBUG("[runtime] plan_updated turn=" + to_string(event.turn_id) +
                       " steps=" + to_string(plan->steps) +
                       " completed=" + to_string(plan->completed) +
                       " blocked=" + to_string(plan->blocked) +
                       " active=" + to_string(plan->active_step));
    } else if (const auto* budget = std::get_if<BudgetUpdated>(&data)) {
        const auto& snap = budget->budget;
        MINT_LOG_TRACE("[runtime] budget_updated turn=" + to_string(event.turn_id) +
                       " requests=" + to_string(snap.requests) +
                       " input=" + to_string(snap.input) +
                       " cached=" + (snap.cache_complete ? to_string(snap.cached) : "na") +
                       " output=" + to_string(snap.output) +
                       " unconfirmed=" + to_string(snap.unconfirmed) +
                       " overrun=" + bool_text(snap.overrun));
    } else if (const auto* summary = std::get_if<SemanticSummaryFinished>(&data)) {
        const auto level =
            summary->status == ExecutionStatus::Succeeded ? logging::Level::Debug : logging::Level::Warn;
        MINT_LOG_AT(level, "[runtime] semantic_summary_finished turn=" + to_string(event.turn_id) +
                               " status=" + execution_status_text(summary->status) +
                               " duration_ms=" + format_ms(summary->duration) +
                               " requests=" + to_string(summary->usage.requests));
    }
}

} // namespace mint（命名空间结束）
