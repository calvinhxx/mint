#include "cli/display.h"
#include "runtime/execution_trace.h"
#include "support/check.h"

#include <chrono>

namespace {
using namespace mint;
using namespace std::chrono_literals;

using mint::test::check;

void timeline() {
    ExecutionTrace history;
    const BudgetSnapshot first{1, 0, 100, 20, 10, 100001, true};
    const BudgetSnapshot final{3, 1, 300, 20, 30, 300001, false, true, {100, 10, 100000}};
    history({9, 1, 0, TurnStarted{8, 16}});
    history({9, 2, 0, BudgetUpdated{first}, 4ms});
    history({9, 3, 0, ParallelSubagentsStarted{}, 6ms});
    history({9, 4, 1, InferenceStarted{1, false}, 8ms});
    history({9, 5, 1, InferenceFinished{1, ExecutionStatus::Failed, 0, 6ms}, 14ms});
    history({9, 6, 2, InferenceStarted{1, true}, 7ms});
    history({9, 7, 2, InferenceFinished{1, ExecutionStatus::Succeeded, 0, 1245us}, 8245us});
    history({9, 8, 0, BudgetUpdated{final}, 15ms});
    history({9, 9, 0, TurnFinished{TurnStatus::Failed, final}, 16321us});

    const auto& trace = *history.latest();
    const auto summary = format_trace(trace, true);
    check(summary == "Trace #9  failed  16.321 ms  requests=3  Confirmed est. $0.000201"
                     "  Reserved $0.000100  unconfirmed=1  over budget\n");
    const auto text = format_trace(trace);
    check(text.starts_with(summary) && text.find("Sub 2") < text.find("Sub 1"));
    check(text.find("ok  1.245 ms") != text.npos && text.find("failed  6.000 ms") != text.npos);
    check(text.find("+$0.000101  total $0.000101") != text.npos);
    check(text.find("cached=n/a  confirmed in=200 out=20  reserved in=100 out=10") != text.npos);
    check(trace.events[3].subagent_id == 1 && format_trace(trace) == text);
}

void reservations() {
    ExecutionTrace history;
    TurnBudget budget;
    budget.reserve(100);
    history({1, 1, 0, TurnStarted{}});
    history({1, 2, 0, BudgetUpdated{budget.snapshot()}});
    history({1, 3, 0, TurnFinished{TurnStatus::Failed, budget.snapshot()}});
    const auto failed = format_trace(*history.latest());
    check(failed.find("requests=1  Reserved $0.018507  unconfirmed=1") != failed.npos);
    check(failed.find("reserved in=100 out=4096") != failed.npos && failed.find("Est.") == failed.npos);
    budget.settle_output(0, 10);
    history({2, 1, 0, TurnStarted{}});
    history({2, 2, 0, BudgetUpdated{budget.snapshot()}});
    history({2, 3, 0, TurnFinished{TurnStatus::Completed, budget.snapshot()}});
    const auto partial = format_trace(*history.latest());
    check(partial.find("confirmed in=0 out=10  reserved in=100 out=0") != partial.npos);
    check(partial.find("Confirmed est. $0.000045  Reserved $0.000075") != partial.npos);
}

void tool_details() {
    ExecutionTrace history;
    history({1, 1, 0, TurnStarted{}});
    history({1, 2, 0, ToolStarted{1, 1, "read_file"}, 10us});
    history({1, 3, 0, ToolFinished{1, 1, ExecutionStatus::Succeeded, false, 57us}, 90ms});
    history({1, 4, 0, ToolFinished{1, 2, ExecutionStatus::Succeeded, true}, 90ms});
    history({1, 5, 0, TurnFinished{TurnStatus::Cancelled, {}}, 91ms});
    const auto text = format_trace(*history.latest());
    check(text.find("cancelled") != text.npos && text.find("Tool 1  read_file") != text.npos);
    check(text.find("Tool 1  ok  0.057 ms") < text.find("Tool 2  reused\n"));
    check(text.find("Tool 2  reused\n") != text.npos);
}

void external_costs() {
    ExecutionTrace history;
    history({3, 1, 0, TurnStarted{}});
    history({3, 2, 1, SubagentStarted{true}, 1ms});
    history({3, 3, 1, SubagentFinished{2, 1, true}, 5ms});
    history({3, 4, 0, TurnFinished{TurnStatus::Completed, {.requests = 2, .nano_usd = 200000},
                                   {1, 1, 2, 1}}, 7ms});
    const auto text = format_trace(*history.latest());
    check(text.find("requests=2  Est. $0.000200") != text.npos);
    check(text.find("External 1/1 reported  requests=2  tools=1  external fees excluded") != text.npos);
    check(text.find("External investigation started") != text.npos);
}
} // namespace（匿名命名空间）

int main() {
    timeline();
    reservations();
    tool_details();
    external_costs();
}
