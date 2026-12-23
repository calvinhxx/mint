#include "runtime/agent_runtime.h"
#include "runtime/execution_trace.h"
#include "support/check.h"

#include <memory>
#include <stdexcept>
#include <utility>

namespace {
using namespace mint;
using mint::test::check;

struct Host final : AgentBackend {
    bool fail = false;
    bool supports_parallel() const noexcept override { return true; }
    AgentReport run(const AgentTask& task) const override {
        if (fail) throw std::runtime_error("private backend diagnostics");
        check(!task.parallel && task.task == std::to_string(task.id));
        return {"indexed " + task.task, 2, 1};
    }
};

struct ModelStub final : Provider {
    explicit ModelStub(std::size_t host) : Provider({"test", "local", {}}), host_id(host) {}
    std::string_view protocol() const override { return "test"; }
    void preflight() const override {}
    ContextReport take_context() override { return {}; }
    ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t) override {
        budget.reserve(100);
        budget.settle({80, 10, 10}, true);
        if (turn.subagent) {
            check(turn.subagent_id != host_id && !turn.parallel_subagent && turn.messages.size() == 1);
            if (turn.steps.empty()) return {"", {{"p", "probe", {}}}, {}};
            check(turn.steps.front().results.front().output == "found");
            return {"native " + turn.messages.front().content, {}, {}};
        }
        if (turn.messages.back().content == "simple") return {"simple", {}, {}};
        if (turn.steps.empty())
            return {"", {{"a", "delegate_task", {{"task", "1"}}},
                         {"b", "delegate_task", {{"task", "2"}}}}, {}};
        const auto& reports = turn.steps.front().results;
        check(turn.answer_only && reports.size() == 2);
        check(reports[0].output == (host_id == 1 ? "indexed 1" : "native 1"));
        check(reports[1].output == (host_id == 2 ? "indexed 2" : "native 2"));
        return {"done", {}, {}};
    }

    std::size_t host_id;
};

void mixed(std::size_t host_id) {
    auto host = std::make_shared<Host>();
    AgentBackends slots{};
    slots[host_id - 1] = host;
    const auto provider = [=] { return std::make_unique<ModelStub>(host_id); };
    const AgentConfig config{.max_steps = 6, .max_calls = 4, .delegation = true, .parallel_subagents = true};
    // A mixed pair must have exactly one native child provider, in either order.
    // 无论启动顺序如何，混合委派都必须且只需提供一个原生子代理服务。
    for (bool extra : {false, true}) {
        ModelRouter invalid(provider(), extra ? provider() : nullptr, {}, 8192, extra ? provider() : nullptr);
        try {
            AgentRuntime rejected({}, std::move(invalid), config, {}, slots);
            throw std::logic_error("Accepted a mismatched provider count");
        } catch (const std::invalid_argument&) {}
    }
    ToolRegistry tools;
    tools.add({.name = "probe", .description = "Look up a symbol", .parameters = {},
               .parallel = true, .delegatable = true}, [](const auto&) { return "found"; });
    AgentRuntime runtime(std::move(tools), ModelRouter(provider(), provider(), {}, 8192), config, {}, slots);
    ExecutionTrace traces;
    auto subscription = runtime.subscribe(std::ref(traces));
    const auto result = runtime.ask("inspect");
    check(result.answer == "done" && result.external == ExternalUsage{1, 1, 2, 1});
    const auto& budget = runtime.last_usage()->budget;
    check(budget.requests(false) == 2 && budget.requests(true) == 2);
    check(budget.snapshot().requests + result.external.requests == config.max_steps);
    std::size_t starts = 0, finishes = 0, inference = 0;
    for (const auto& event : traces.latest()->events) {
        check(!std::holds_alternative<ParallelSubagentsStarted>(event.data));
        if (const auto* start = std::get_if<SubagentStarted>(&event.data))
            check(event.subagent_id == ++starts && start->external == (starts == host_id));
        if (const auto* end = std::get_if<SubagentFinished>(&event.data))
            check(event.subagent_id == ++finishes && end->external == (finishes == host_id));
        if (std::holds_alternative<InferenceStarted>(event.data)) {
            check(event.subagent_id != host_id);
            ++inference;
        }
    }
    check(starts == 2 && finishes == 2 && inference == 4);
    const auto& terminal = std::get<TurnFinished>(traces.latest()->events.back().data);
    check(terminal.external == result.external && terminal.budget == budget.snapshot());

    host->fail = true;
    const auto failed = runtime.ask("fail");
    check(failed.status == TurnStatus::Failed && failed.error.find("private") == failed.error.npos);
    check(failed.external == ExternalUsage{1, 0, 0, 0} && runtime.state().session.history().size() == 2);
    check(runtime.last_usage()->budget.snapshot().requests == (host_id == 1 ? 1u : 3u));
    const auto next = runtime.ask("simple");
    check(next.answer == "simple" && next.external == ExternalUsage{});
}
} // namespace（匿名命名空间）

int main() {
    mixed(1);
    mixed(2);
}
