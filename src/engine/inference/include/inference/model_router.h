#pragma once

#include "inference/provider.h"
#include "inference/usage.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mint {

class ModelRouter {
public:
    static constexpr std::size_t max_parallel_slots = 8;
    ModelRouter(std::unique_ptr<Provider> primary, std::unique_ptr<Provider> child,
                BudgetLimits limits, std::size_t context_target, std::unique_ptr<Provider> second = {});
    ModelRouter(std::unique_ptr<Provider> primary, std::vector<std::unique_ptr<Provider>> children,
                BudgetLimits limits, std::size_t context_target);
    ~ModelRouter();
    ModelRouter(ModelRouter&&) noexcept;
    ModelRouter& operator=(ModelRouter&&) noexcept;
    // Only the first parent request sets the balance for the entire turn and all workers.
    // 仅主代理首个请求设置整轮及所有子代理共用的余额。
    ModelReply operator()(const Turn& turn, std::optional<std::uint64_t> run_balance = {});
    void preflight() const;
    bool same_routes(const ModelRouter& other) const;
    // Read only between requests on the caller thread, after any parallel workers have joined.
    // 仅由调用线程在请求之间读取，并发工作线程必须已经全部退出。
    BudgetSnapshot budget_snapshot() const;
    bool has_followup_room() const;
    std::optional<std::size_t> request_estimate() const;
    TurnUsage take_usage();
    // Use the main provider without starting a new parent turn or replacing its context report.
    // 复用主服务，不开启新一轮预算，也不覆盖主请求的上下文报告。
    ModelReply summarize(const Turn& request, TurnBudget& budget);
    const ModelProfile& primary() const { return primary_->profile(); }
    const ModelProfile* child() const { return children_.empty() ? nullptr : children_[0].profile(); }
    const ModelProfile* second_child() const { return children_.size() < 2 ? nullptr : children_[1].profile(); }
    const ModelProfile* child(std::size_t index) const {
        return index < children_.size() ? children_[index].profile() : nullptr;
    }
    std::size_t context_target() const { return byte_target(primary()); }
    const BudgetLimits& limits() const { return limits_; }
    ContextPolicy window_policy() const { return context_policy(primary().window, limits_.per_request); }
    std::string session_scope() const;
    std::vector<ModelRouteInfo> routes() const;

private:
    struct Child {
        std::unique_ptr<Provider> provider;
        const ModelProfile* profile() const { return provider ? &provider->profile() : nullptr; }
    };
    struct ActiveBudget {
        std::optional<TurnBudget> budget{};
        std::size_t slot = 0;
    };
    struct Admission;
    struct Sync;
    std::size_t byte_target(const ModelProfile& profile) const;
    void collect_children();

    std::unique_ptr<Sync> sync_;
    std::unique_ptr<Provider> primary_;
    std::vector<Child> children_;
    std::vector<std::unique_ptr<Provider>> extra_providers_;
    std::vector<ActiveBudget> active_budgets_;
    BudgetLimits limits_;
    TurnBudget budget_;
    std::size_t context_target_;
    std::optional<std::uint64_t> initial_input_;
    std::optional<std::uint64_t> final_input_;
    std::optional<std::uint64_t> final_output_;
};

} // namespace mint（命名空间结束）
