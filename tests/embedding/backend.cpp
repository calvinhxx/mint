#include "agent/backend.h"
#include "core/cancellation.h"
#include "runtime/agent_runtime.h"

#include <cstddef>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
constexpr auto header = "src/engine/runtime/include/runtime/agent_runtime.h";

// The host receives a symbol and a bounded task, without the parent's chat or tools.
// 宿主只接收符号名和受限任务，不接收主代理的对话或工具。
class SymbolIndex final : public mint::AgentBackend {
public:
    mint::AgentReport run(const mint::AgentTask& task) const override {
        mint::check_cancelled(task.cancelled);
        if (task.id != 1 || task.parallel || !task.max_steps || !task.max_calls || !task.max_parallel_reads)
            throw std::logic_error("Expected a serial task with room for one lookup");
        return {.text = symbols_.at(task.task), .requests = 1, .calls = 1};
    }

private:
    const std::map<std::string, std::string> symbols_{{"AgentRuntime", header}};
};

class ScriptedProvider final : public mint::Provider {
public:
    ScriptedProvider() : Provider({"demo", "local", {0, 0, 0}}) {}
    std::string_view protocol() const override { return "demo"; }
    void preflight() const override {}
    mint::ContextReport take_context() override { return {}; }

    mint::ModelReply infer(const mint::Turn& turn, mint::TurnBudget& budget, std::size_t) override {
        budget.reserve(64);
        budget.settle({64, 0, 8}, true);
        if (turn.steps.empty())
            return {"", {{"lookup", "delegate_task", {{"task", "AgentRuntime"}}}}, {}};
        const auto& report = turn.steps.back().results.at(0);
        if (report.failed || !turn.answer_only) throw std::logic_error("Expected the final lookup report");
        return {"Declared in " + report.output, {}, {}};
    }
};
} // namespace（匿名命名空间）

int main() {
    mint::AgentBackends backends{};
    backends[0] = std::make_shared<SymbolIndex>();
    mint::ModelRouter router(std::make_unique<ScriptedProvider>(), nullptr, {}, 8192);
    // Delegation and the host lookup consume both tool slots. Only parent requests use the provider.
    // 委派和宿主查询各占一次工具额度。只有主代理的请求经过模型服务。
    mint::AgentConfig config{.max_steps = 4, .max_calls = 2, .max_parallel_reads = 1, .delegation = true};
    mint::AgentRuntime runtime({}, std::move(router), config, {}, std::move(backends));
    const auto result = runtime.ask("Which header declares AgentRuntime?");
    if (!result.answered()) {
        std::cerr << result.error << '\n';
        return 1;
    }
    std::cout << result.answer << '\n';
    const auto& budget = runtime.last_usage()->budget;
    return result.answer == std::string("Declared in ") + header && runtime.state().session.history().size() == 2 &&
           budget.requests(false) == 2 && budget.requests(true) == 0 &&
           result.external == mint::ExternalUsage{1, 1, 1, 1} ? 0 : 1;
}
