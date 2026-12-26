#include "cli/cli_options.h"
#include "cli/log_bridge.h"
#include "logging/log.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <chrono>
#include <filesystem>
#include <string>

int main() {
    using namespace mint;
    using namespace std::chrono_literals;
    namespace fs = std::filesystem;
    using mint::test::check;
    using mint::test::read_bytes;

    const mint::test::EnvVar level("SPDLOG_LEVEL");
    const mint::test::EnvVar file("SPDLOG_FILE");
    logging::shutdown();
    log_runtime_event({1, 1, 0, TurnStarted{8, 16}});

    test::TempDir dir("log-bridge");
    const fs::path log_path = dir.path / "bridge.log";

    {
        logging::InitializationOptions options;
        options.enable_stderr = false;
        options.default_level = logging::Level::Trace;
        options.log_file_path = log_path;
        logging::Guard guard(options);

        const BudgetSnapshot partial{2, 1, 120, 40, 30, 5000, false, true, {20, 10, 1000}};
        const BudgetSnapshot complete{2, 0, 120, 40, 30, 5000, true, false, {}};

        log_runtime_event({7, 1, 0, TurnStarted{8, 16}});
        log_runtime_event({7, 2, 0, InferenceStarted{1, false}, 1ms});
        log_runtime_event({7, 3, 0, InferenceRetry{1, 2, 429, 250}, 2ms});
        log_runtime_event({7, 4, 0, InferenceFinished{1, ExecutionStatus::Succeeded, 1, 2500us}, 3500us});
        log_runtime_event({7, 5, 0, InferenceFinished{2, ExecutionStatus::Failed, 0, 1000us}, 4500us});
        log_runtime_event({7, 6, 0, ToolStarted{1, 1, "read_file"}, 5ms});
        log_runtime_event({7, 7, 0, ToolFinished{1, 1, ExecutionStatus::Succeeded, false, 750us}, 6ms});
        log_runtime_event({7, 8, 0, ToolFinished{1, 2, ExecutionStatus::Cancelled, true}, 7ms});
        log_runtime_event({7, 9, 0, ParallelReadsStarted{1, 3}, 8ms});
        log_runtime_event({7, 10, 0, ParallelSubagentsStarted{}, 9ms});
        log_runtime_event({7, 11, 1, SubagentStarted{true}, 10ms});
        log_runtime_event({7, 12, 1, SubagentFinished{2, 4, true}, 11ms});
        log_runtime_event({7, 13, 0, PlanUpdated{3, 1, 1, 2}, 12ms});
        log_runtime_event({7, 14, 0, BudgetUpdated{partial}, 13ms});
        log_runtime_event({7, 15, 0, BudgetUpdated{complete}, 14ms});
        log_runtime_event({7, 16, 0, SemanticSummaryFinished{ExecutionStatus::Succeeded, complete, 500us}, 15ms});
        log_runtime_event({7, 17, 0, SemanticSummaryFinished{ExecutionStatus::Failed, partial, 400us}, 16ms});
        log_runtime_event({7, 18, 0, TurnFinished{TurnStatus::Completed, complete, {2, 1, 2, 4}}, 17250us});
        log_runtime_event({8, 1, 0, TurnFinished{TurnStatus::Cancelled, complete}, 500us});
        log_runtime_event({9, 1, 0, TurnFinished{TurnStatus::Failed, partial}, 900us});
        log_runtime_event({10, 1, 0, TurnFinished{TurnStatus::SaveFailed, complete}, 1200us});
        CliOptions agents_cli;
        agents_cli.action = CliAction::Agents;
        log_startup(agents_cli);
    }

    const std::string text = read_bytes(log_path);
    for (const char* expected : {
             "[info]",
             "[runtime] turn_started turn=7 max_steps=8 max_calls=16",
             "[debug]",
             "[runtime] inference_started turn=7 agent=0 step=1 answer_only=false",
             "[runtime] inference_retry turn=7 agent=0 step=1 next_attempt=2 http_status=429 delay_ms=250",
             "[cli] startup action=agents",
             "[runtime] inference_finished turn=7 agent=0 step=1 status=succeeded duration_ms=2.500 tool_calls=1",
             "[warning]",
             "[runtime] inference_finished turn=7 agent=0 step=2 status=failed duration_ms=1.000 tool_calls=0",
             "[runtime] tool_started turn=7 step=1 index=1 name=read_file",
             "[runtime] tool_finished turn=7 step=1 index=1 status=succeeded reused=false duration_ms=0.750",
             "[runtime] tool_finished turn=7 step=1 index=2 status=cancelled reused=true",
             "[runtime] parallel_reads_started turn=7 step=1 workers=3",
             "[runtime] parallel_subagents_started turn=7",
             "[runtime] subagent_started turn=7 agent=1 external=true",
             "[runtime] subagent_finished turn=7 agent=1 requests=2 calls=4 external=true",
             "[runtime] plan_updated turn=7 steps=3 completed=1 blocked=1 active=2",
             "[trace]",
             "[runtime] budget_updated turn=7 requests=2 input=120 cached=na output=30 unconfirmed=1 overrun=true",
             "[runtime] budget_updated turn=7 requests=2 input=120 cached=40 output=30 unconfirmed=0 overrun=false",
             "[runtime] semantic_summary_finished turn=7 status=succeeded duration_ms=0.500 requests=2",
             "[runtime] semantic_summary_finished turn=7 status=failed duration_ms=0.400 requests=2",
             "[runtime] turn_finished turn=7 status=completed elapsed_ms=17.250 requests=2 unconfirmed=0 overrun=false external_completed=1/2",
             "[runtime] turn_finished turn=8 status=cancelled elapsed_ms=0.500 requests=2 unconfirmed=0 overrun=false",
             "[error]",
             "[runtime] turn_finished turn=9 status=failed elapsed_ms=0.900 requests=2 unconfirmed=1 overrun=true",
             "[runtime] turn_finished turn=10 status=save_failed elapsed_ms=1.200 requests=2 unconfirmed=0 overrun=false",
         }) {
        check(text.find(expected) != std::string::npos, expected);
    }
}
