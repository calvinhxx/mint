#include "inference/model_router.h"
#include "core/cancellation.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

bool same_endpoint(const Provider& a, const Provider& b) {
    return a.protocol() == b.protocol() && a.profile().base_url == b.profile().base_url;
}

// Every successful adapter call must account for exactly one request.
// 每次服务适配器成功返回时，必须已为恰好一次请求记账。
ModelReply infer_once(Provider& provider, TurnBudget& budget, const Turn& turn, std::size_t target) {
    budget.select_price(provider.profile().price, turn.subagent);
    const auto before = budget.requests(turn.subagent);
    auto result = provider.infer(turn, budget, target);
    const auto after = budget.requests(turn.subagent);
    if (after == before) throw std::logic_error("Provider returned without reserving its request.");
    if (after != before + 1) throw std::logic_error("Expected one reservation per provider call.");
    return result;
}

ContextReport collect_context(Provider& provider) noexcept {
    try {
        return provider.take_context();
    } catch (...) {
        return ContextReport{.unavailable = true};
    }
}

std::vector<std::unique_ptr<Provider>> pack_legacy_children(std::unique_ptr<Provider> child,
                                                            std::unique_ptr<Provider> second) {
    if (second && !child) throw std::invalid_argument("Missing first subagent provider.");
    std::vector<std::unique_ptr<Provider>> list;
    if (child) list.push_back(std::move(child));
    if (second) list.push_back(std::move(second));
    return list;
}

} // namespace（匿名命名空间）

// Each group of contiguous launch IDs has its own first-reservation barrier.
// 每组连续启动编号的任务使用独立的首次预留同步点。
struct ModelRouter::Admission {
    std::mutex mutex;
    std::condition_variable ready;
    const std::size_t first_id;
    const std::size_t expected;
    std::array<bool, max_parallel_slots> arrived{};

    Admission(std::size_t first, std::size_t count) : first_id(first), expected(count) {}

    void mark_arrived(std::size_t slot) {
        arrived.at(slot) = true;
        ready.notify_all();
    }

    bool all_ready(const std::function<bool(std::size_t)>& withdrawn,
                   const std::function<bool()>& sibling_cancelled) const {
        for (std::size_t i = 0; i < expected; ++i) {
            if (arrived[i] || (withdrawn && withdrawn(i))) continue;
            // Preserve the two-worker callback for existing embedded hosts.
            // 保留现有嵌入宿主使用的双线程回调。
            return expected == 2 && !withdrawn && sibling_cancelled && sibling_cancelled();
        }
        return true;
    }

    void wait(std::size_t slot, const std::function<bool()>& cancelled,
              const std::function<bool(std::size_t)>& withdrawn, const std::function<bool()>& sibling_cancelled) {
        std::unique_lock lock(mutex);
        mark_arrived(slot);
        while (!all_ready(withdrawn, sibling_cancelled)) {
            check_cancelled(cancelled);
            ready.wait_for(lock, std::chrono::milliseconds(10));
        }
        check_cancelled(cancelled);
    }
};

struct ModelRouter::Sync {
    std::mutex mutex;
    std::shared_ptr<Admission> admission;
};

ModelRouter::ModelRouter(std::unique_ptr<Provider> primary, std::vector<std::unique_ptr<Provider>> children,
                         BudgetLimits limits, std::size_t context_target)
    : sync_(std::make_unique<Sync>()), primary_(std::move(primary)),
      limits_(limits), budget_(limits), context_target_(context_target) {
    if (!primary_) throw std::invalid_argument("Missing primary model provider.");
    if (!primary_->profile().price.valid()) throw std::invalid_argument("Invalid primary model price.");
    children_.reserve(children.size());
    for (auto& provider : children) {
        if (!provider) throw std::invalid_argument("Missing subagent provider.");
        if (!provider->profile().price.valid()) throw std::invalid_argument("Invalid subagent model price.");
        children_.push_back(Child{std::move(provider)});
    }
    // Pre-size worker slots and overflow clones so parallel turns never reallocate under lock.
    // 预分配工作槽位和溢出克隆容器，确保并发轮次在持锁期间不触发重分配。
    active_budgets_.resize(std::max(max_parallel_slots, children_.size()));
    if (children_.size() < max_parallel_slots) {
        extra_providers_.resize(max_parallel_slots - children_.size());
    }
}

ModelRouter::ModelRouter(std::unique_ptr<Provider> primary, std::unique_ptr<Provider> child,
                         BudgetLimits limits, std::size_t context_target, std::unique_ptr<Provider> second)
    : ModelRouter(std::move(primary), pack_legacy_children(std::move(child), std::move(second)),
                  limits, context_target) {}

ModelRouter::~ModelRouter() = default;
ModelRouter::ModelRouter(ModelRouter&&) noexcept = default;
ModelRouter& ModelRouter::operator=(ModelRouter&&) noexcept = default;

std::size_t ModelRouter::byte_target(const ModelProfile& profile) const {
    if (context_target_) return context_target_;
    const auto policy = context_policy(profile.window, limits_.per_request);
    if (policy.fallback) return 65536;
    const auto bytes = std::min<std::uint64_t>(policy.capacity, 16 * 1024 * 1024) * 3;
    return static_cast<std::size_t>(std::min<std::uint64_t>(bytes, 16 * 1024 * 1024));
}

void ModelRouter::collect_children() {
    for (auto& entry : active_budgets_) {
        if (!entry.budget) continue;
        budget_.include_child(*entry.budget, entry.slot);
        entry.budget.reset();
    }
    if (sync_) sync_->admission.reset();
}

bool ModelRouter::same_routes(const ModelRouter& other) const {
    const auto same = [](const auto& a, const auto& b) {
        if (!a || !b) return !a && !b;
        return same_endpoint(*a, *b);
    };
    if (!same(primary_, other.primary_)) return false;
    if (children_.size() != other.children_.size()) return false;
    for (std::size_t i = 0; i < children_.size(); ++i)
        if (!same(children_[i].provider, other.children_[i].provider)) return false;
    return true;
}

std::vector<ModelRouteInfo> ModelRouter::routes() const {
    std::vector<ModelRouteInfo> result;
    result.reserve(1 + children_.size());
    const auto append = [&](const Provider& provider) {
        const auto& profile = provider.profile();
        result.push_back({profile.model, std::string(provider.protocol()), profile.price,
                          profile.price_source, same_endpoint(provider, *primary_)});
    };
    append(*primary_);
    for (const auto& slot : children_)
        if (slot.provider) append(*slot.provider);
    return result;
}

void ModelRouter::preflight() const {
    primary_->preflight();
    for (std::size_t i = 0; i < children_.size(); ++i) {
        if (!children_[i].provider) continue;
        try {
            children_[i].provider->preflight();
        } catch (const std::runtime_error& error) {
            const auto label = i == 0 ? std::string("Subagent configuration: ")
                                      : "Subagent " + std::to_string(i + 1) + " configuration: ";
            throw std::runtime_error(label + error.what());
        }
    }
}

ModelReply ModelRouter::operator()(const Turn& turn, std::optional<std::uint64_t> run_balance) {
    check_cancelled(turn.cancelled);
    // The scheduler joins the group before the next parent request or serial child.
    // 调度器会先等待整个任务组结束，再恢复主代理或启动串行子代理。
    if (!turn.subagent || (!turn.parallel_subagent && turn.steps.empty())) collect_children();
    if (!turn.subagent && turn.steps.empty() && !turn.context_compacted) {
        initial_input_.reset();
        final_input_.reset();
        final_output_.reset();
        budget_ = TurnBudget(limits_, run_balance);
        // Check every route before the first billable request.
        // 首次计费请求前检查所有路由。
        preflight();
    }
    if (turn.parallel_subagent && (!turn.subagent || !second_child() || !turn.cancelled))
        throw std::runtime_error("Parallel subagent providers unavailable.");
    if (turn.subagent && second_child()) {
        if (!turn.subagent_id) throw std::logic_error("Invalid subagent id.");
        if (turn.parallel_subagent) {
            const std::size_t group = std::max<std::size_t>(2, turn.parallel_group_size);
            if (group > max_parallel_slots) throw std::logic_error("Invalid subagent group size.");
            const std::size_t slot = turn.parallel_group_size > 1 ? turn.parallel_slot : (turn.subagent_id - 1);
            if (slot >= group || turn.subagent_id <= slot) throw std::logic_error("Invalid subagent id.");
            const auto first = turn.subagent_id - slot;
            Provider* provider = nullptr;
            TurnBudget* worker_budget = nullptr;
            {
                const std::lock_guard lock(sync_->mutex);
                // One parent reply may contain multiple groups and serial tasks. Settle the
                // previous group exactly once before any worker takes a share of the remainder.
                // 同一次主代理回复可能包含多组并发及串行任务。在任何线程分配剩余额度前，
                // 只结算一次已经结束的上一组任务。
                if (!sync_->admission || sync_->admission->first_id != first) {
                    collect_children();
                    sync_->admission = std::make_shared<Admission>(first, group);
                } else if (sync_->admission->expected != group) {
                    throw std::logic_error("Inconsistent subagent group size.");
                }
                if (slot < children_.size()) {
                    provider = children_[slot].provider.get();
                } else {
                    // Fall back to modulo cloning when parallel slots exceed configured child providers.
                    // 当并发槽位超过已配置的子代理服务商数量时，回退为取模克隆。
                    auto& extra = extra_providers_[slot - children_.size()];
                    if (!extra) extra = children_[slot % children_.size()].provider->clone();
                    if (!extra) throw std::runtime_error("Parallel subagent providers unavailable.");
                    provider = extra.get();
                }
                // Parent budget stays immutable during a group. Each slot owns its outstanding reservation.
                // 并发执行期间主预算保持只读，每个槽位分别持有自己的待结算预留。
                auto& entry = active_budgets_[slot];
                if (!entry.budget) {
                    auto before_first = [gate = sync_->admission, slot, stop = turn.cancelled,
                                         withdrawn = turn.slot_cancelled, sibling = turn.sibling_cancelled] {
                        gate->wait(slot, stop, withdrawn, sibling);
                    };
                    entry.slot = slot;
                    entry.budget.emplace(budget_.child_budget_share(group, slot, std::move(before_first)));
                }
                worker_budget = &*entry.budget;
            }
            return infer_once(*provider, *worker_budget, turn, byte_target(provider->profile()));
        }
        const std::size_t slot = (turn.subagent_id - 1) % children_.size();
        auto* provider = children_[slot].provider.get();
        auto& entry = active_budgets_[slot];
        if (!entry.budget) {
            entry.slot = slot;
            entry.budget.emplace(budget_.child_budget_share(1, 0, {}));
        }
        return infer_once(*provider, *entry.budget, turn, byte_target(provider->profile()));
    }
    auto* provider = turn.subagent ? (children_.empty() ? nullptr : children_[0].provider.get()) : primary_.get();
    if (!provider) throw std::runtime_error("Subagent model unavailable. Enable --delegate.");
    if (turn.subagent) return infer_once(*provider, budget_, turn, byte_target(provider->profile()));
    // Measure one settled parent call, never the total bill across tools, workers or summaries.
    // 仅测量已结算的单次主请求，不能用工具回放、子代理和摘要的累计账单代替。
    const auto before = budget_.snapshot();
    final_input_.reset();
    final_output_.reset();
    auto result = infer_once(*provider, budget_, turn, context_target());
    const auto after = budget_.snapshot();
    if (after.unconfirmed == before.unconfirmed) {
        final_input_ = after.input - before.input;
        final_output_ = after.output - before.output;
    }
    if (turn.steps.empty()) initial_input_ = final_input_;
    return result;
}

ModelReply ModelRouter::summarize(const Turn& request, TurnBudget& budget) {
    if (!request.summarizing || !request.answer_only || request.subagent || request.text_delta ||
        !request.steps.empty() || !request.tools.empty())
        throw std::logic_error("Expected an isolated summary request.");
    check_cancelled(request.cancelled);
    auto ledger = budget.summary_budget();
    // Keep reservations even if transport, parsing or cancellation interrupts the auxiliary call.
    // 即使额外请求因传输、解析或取消而中断，也要保留预留费用。
    struct Collect {
        TurnBudget& parent;
        const TurnBudget& ledger;
        Provider& provider;
        ~Collect() {
            parent.include_summary(ledger);
            collect_context(provider);
        }
    } collect{budget, ledger, *primary_};
    return infer_once(*primary_, ledger, request, context_target());
}

BudgetSnapshot ModelRouter::budget_snapshot() const {
    auto sum = budget_.snapshot();
    // Only outstanding child slots are absent from the parent tally.
    // 主代理账本中仅缺少还未归并的子代理槽位。
    for (const auto& slot : active_budgets_) {
        if (!slot.budget) continue;
        sum += slot.budget->snapshot();
    }
    sum.overrun = sum.overrun || sum.input > limits_.input || sum.output > limits_.output ||
                  sum.nano_usd > budget_.cost_limit();
    return sum;
}

bool ModelRouter::has_followup_room() const {
    // Check the minimum framing and output without spending or draining pending worker charges.
    // 校验最小协议余量和输出额度，不产生预留或提前结转子代理账本。
    auto check = budget_;
    for (const auto& entry : active_budgets_)
        if (entry.budget) check.include_child(*entry.budget, entry.slot);
    check.select_price(primary().price, false);
    return check.input_room() > TurnBudget::request_framing;
}

std::optional<std::size_t> ModelRouter::request_estimate() const {
    if (!final_input_ || !*final_input_ || !final_output_) return std::nullopt;
    auto limits = budget_.limits();
    limits.price = primary().price;
    return budget_snapshot().estimate_requests(limits, *final_input_, *final_output_);
}

TurnUsage ModelRouter::take_usage() {
    collect_children();
    // Optional context reporting cannot invalidate an answer or leave the turn's budget undrained.
    // 可选的上下文报告失败时，仍须保留答案并完成本轮预算汇总。
    auto context = collect_context(*primary_);
    context.initial_input = std::exchange(initial_input_, {});
    context.final_input = std::exchange(final_input_, {});
    context.final_output = std::exchange(final_output_, {});
    for (const auto& slot : children_)
        if (slot.provider) collect_context(*slot.provider);
    for (const auto& extra : extra_providers_)
        if (extra) collect_context(*extra);
    TurnUsage usage{std::exchange(budget_, TurnBudget(limits_)), std::move(context), {}, {}};
    try {
        usage.model = primary().model;
        if (child()) usage.children[0] = child()->model;
        if (second_child()) usage.children[1] = second_child()->model;
    } catch (...) {
        usage.context.unavailable = true;
    }
    return usage;
}

std::string ModelRouter::session_scope() const {
    // Preserve existing Responses snapshots while separating protocols on a shared gateway.
    // 兼容既有 Responses 快照，同时隔离同一网关上的不同协议。
    if (primary_->protocol() == "Responses") return primary().base_url;
    return std::string(primary_->protocol()) + "\n" + primary().base_url;
}

} // namespace mint（命名空间结束）
