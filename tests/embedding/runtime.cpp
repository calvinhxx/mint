#include "runtime/agent_runtime.h"

#include <iostream>
#include <memory>
#include <utility>

#if __has_include("session/session_store.h") || __has_include("transport/http.h") || \
    __has_include("providers/provider_config.h") || __has_include("cli/console.h") || \
    __has_include("stdio/process.h") || __has_include("logging/log.h") || \
    __has_include("lsp/lsp_client.h") || __has_include("mcp/mcp_client.h") || \
    __has_include("workspace/workspace.h") || __has_include("platform/paths.h")
#error "The runtime exposed a concrete adapter"
#endif

// A deterministic provider requests a tool and then answers from its result. No API key is needed.
// 确定性的模拟服务先请求工具，再用工具结果作答，无需 API 密钥。
class LocalProvider final : public mint::Provider {
public:
    LocalProvider() : Provider({"demo", "local", {0, 0, 0}}) {}
    std::string_view protocol() const override { return "demo"; }
    void preflight() const override {}
    mint::ContextReport take_context() override { return {}; }

    mint::ModelReply infer(const mint::Turn& turn, mint::TurnBudget& budget, std::size_t) override {
        budget.reserve(64);
        budget.settle({64, 0, 8}, true);
        if (turn.steps.empty()) return {"", {{"one", "project_name", {}}}, {}};
        return {turn.steps.back().results.front().output, {}, {}};
    }
};

int main() {
    mint::ToolRegistry tools;
    tools.add({"project_name", "Get the project name", {}}, [](const auto&) { return "Mint"; });
    mint::ModelRouter models(std::make_unique<LocalProvider>(), nullptr, {}, 8192);
    mint::AgentRuntime runtime(std::move(tools), std::move(models));
    std::size_t calls = 0;
    auto subscription = runtime.subscribe([&](const mint::RuntimeEvent& event) {
        if (const auto* start = std::get_if<mint::ToolStarted>(&event.data))
            std::cerr << "Tool " << start->index << "  " << start->name << '\n';
        if (std::holds_alternative<mint::ToolFinished>(event.data)) ++calls;
        if (const auto* usage = std::get_if<mint::BudgetUpdated>(&event.data))
            std::cerr << "Requests " << usage->budget.requests << "  Input " << usage->budget.input << '\n';
    });
    const auto result = runtime.ask("Which project is this?");
    if (!result.answered()) {
        std::cerr << result.error << '\n';
        return 1;
    }
    std::cout << result.answer << '\n';
    return result.answer == "Mint" && calls == 1 && runtime.last_usage()->budget.requests(false) == 2 ? 0 : 1;
}
