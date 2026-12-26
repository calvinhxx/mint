#include "inference/budget.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace mint {

bool Price::valid() const {
    if (unknown) return true;
    if (long_threshold && (!long_input_multiplier || !long_output_percent ||
                           long_threshold > TurnBudget::maximum_tokens)) return false;
    if (free()) return true;
    if (!input || !output || cached > input || std::max(input, write) > maximum_rate ||
        output > maximum_rate) return false;
    // Check before multiplying, including the tier used when the server exceeds our estimate.
    // 在相乘前校验，覆盖服务端实际输入超过预估并跨入高价档的情况。
    return !long_threshold || (long_input_multiplier <= maximum_rate / std::max(input, write) &&
                               long_output_percent <= maximum_rate * 100 / output);
}

namespace {

// An aggregate can outlive any individual turn. Never wrap a large total back to a positive balance.
// 累计值的生命周期可跨越多轮，避免累计费用溢出后重新获得可用余额。
template<class T>
T add_capped(T a, T b) noexcept {
    return a + std::min(b, std::numeric_limits<T>::max() - a);
}

Price tier(Price price, std::uint64_t input) {
    if (price.long_threshold && input > price.long_threshold) {
        price.input *= price.long_input_multiplier;
        price.cached *= price.long_input_multiplier;
        price.write *= price.long_input_multiplier;
        price.output = (price.long_output_percent * price.output + 99) / 100;
    }
    return price;
}

std::uint64_t cost(Usage usage, Price price) {
    if (price.unpriced()) return 0;
    price = tier(price, usage.input);
    const auto uncached = usage.input - usage.cached;
    // Reads, writes and ordinary input are disjoint. Reserve at the higher rate when unknown.
    // 缓存读取、写入和普通输入互不重叠。写入量未知时按较高费率预留。
    const auto written = usage.written.value_or(price.write > price.input ? uncached : 0);
    return (uncached - written) * price.input + written * (price.write ? price.write : price.input) +
           usage.cached * price.cached + usage.output * price.output;
}

} // namespace（匿名命名空间）

ReservedUsage& ReservedUsage::operator+=(const ReservedUsage& other) noexcept {
    input = add_capped(input, other.input);
    output = add_capped(output, other.output);
    nano_usd = add_capped(nano_usd, other.nano_usd);
    return *this;
}

std::size_t BudgetSnapshot::estimate_requests(const BudgetLimits& limits, std::uint64_t prompt,
                                              std::uint64_t completion) const {
    if (overrun || input >= limits.input || output >= limits.output || nano_usd > limits.nano_usd ||
        !prompt || prompt > TurnBudget::maximum_tokens || completion > TurnBudget::maximum_tokens ||
        !limits.price.valid()) return 0;
    completion = std::max(completion, TurnBudget::minimum_output);
    auto count = std::min((limits.input - input) / prompt, (limits.output - output) / completion);
    const auto charge = cost({.input = prompt, .output = completion}, limits.price);
    if (charge) count = std::min(count, (limits.nano_usd - nano_usd) / charge);
    return static_cast<std::size_t>(count);
}

BudgetSnapshot& BudgetSnapshot::operator+=(const BudgetSnapshot& other) noexcept {
    if (other.requests) cache_complete = (!requests || cache_complete) && other.cache_complete;
    requests = add_capped(requests, other.requests);
    unconfirmed = add_capped(unconfirmed, other.unconfirmed);
    input = add_capped(input, other.input);
    cached = add_capped(cached, other.cached);
    output = add_capped(output, other.output);
    nano_usd = add_capped(nano_usd, other.nano_usd);
    reserved += other.reserved;
    overrun = overrun || other.overrun;
    unpriced = unpriced || other.unpriced;
    return *this;
}

TurnBudget::TurnBudget(BudgetLimits limits, std::optional<std::uint64_t> run_balance) : limits_(limits) {
    if (limits.per_request < minimum_output || limits.per_request > maximum_tokens)
        throw std::invalid_argument("Per-request output limit must be between 16 and 1000000000 tokens.");
    if (!limits.input || limits.input > maximum_tokens ||
        limits.output < minimum_output || limits.output > maximum_tokens)
        throw std::invalid_argument("Invalid turn token limits.");
    select_price(limits.price, false);
    if (run_balance && *run_balance <= limits_.nano_usd) {
        limits_.nano_usd = *run_balance;
        run_limited_ = true;
    }
}

void TurnBudget::select_price(Price price, bool subagent) {
    if (!price.valid()) throw std::invalid_argument("Invalid model price.");
    active_ = {price, subagent};
}

TurnBudget::Tally& TurnBudget::Tally::operator+=(const Tally& other) {
    tokens.input += other.tokens.input;
    tokens.cached += other.tokens.cached;
    tokens.output += other.tokens.output;
    nanos += other.nanos;
    requests += other.requests;
    unconfirmed += other.unconfirmed;
    reserved += other.reserved;
    complete_cache_data = complete_cache_data && other.complete_cache_data;
    unpriced = unpriced || other.unpriced;
    return *this;
}

TurnBudget::Tally& TurnBudget::child_slot(std::size_t slot) {
    if (slot >= children_.size()) children_.resize(slot + 1);
    return children_[slot];
}

TurnBudget::Tally TurnBudget::total() const {
    auto sum = primary_;
    for (const auto& child : children_) sum += child;
    sum += summary_;
    return sum;
}

BudgetSnapshot TurnBudget::Tally::snapshot(bool overrun) const {
    return {requests, unconfirmed, tokens.input, tokens.cached, tokens.output, nanos,
            tokens.input && !unconfirmed && complete_cache_data, overrun, reserved, unpriced};
}

BudgetSnapshot TurnBudget::snapshot() const {
    auto snap = total().snapshot(overrun_);
    snap.unpriced = snap.unpriced || unpriced_;
    return snap;
}

BudgetSnapshot TurnBudget::role_snapshot(bool subagent) const {
    if (!subagent) return primary_.snapshot();
    Tally children{};
    for (const auto& child : children_) children += child;
    return children.snapshot();
}

BudgetSnapshot TurnBudget::child_snapshot(std::size_t slot) const {
    return slot < children_.size() ? children_[slot].snapshot() : BudgetSnapshot{};
}

BudgetSnapshot TurnBudget::child_snapshot(bool second) const {
    return child_snapshot(static_cast<std::size_t>(second ? 1u : 0u));
}

std::size_t TurnBudget::requests(bool subagent) const {
    if (!subagent) return primary_.requests;
    std::size_t count = 0;
    for (const auto& child : children_) count += child.requests;
    return count;
}

TurnBudget TurnBudget::child_budget_share(std::size_t workers, std::size_t slot_index,
                                          std::function<void()> before_first) const {
    if (overrun_) throw BudgetExceeded("Reported usage exceeded the budget. Stopping this turn.");
    if (workers > 1 && slot_index >= workers)
        throw std::invalid_argument("Invalid subagent slot index.");
    const auto used = total();
    const auto share = [=](std::uint64_t left) {
        if (workers <= 1) return left;
        return left / workers + (slot_index < left % workers ? 1 : 0);
    };
    // A share may legitimately be exhausted even though the original limits are valid.
    // 原始额度合法时，分配给子代理的剩余额度仍可能为零。
    TurnBudget child(limits_);
    auto& limits = child.limits_;
    limits.input = share(limits.input - used.tokens.input);
    limits.output = share(limits.output - used.tokens.output);
    limits.nano_usd = share(limits.nano_usd - used.nanos);
    child.run_limited_ = run_limited_;
    child.before_first_ = std::move(before_first);
    return child;
}

TurnBudget TurnBudget::child_budget(bool parallel, bool second, std::function<void()> before_first) const {
    return child_budget_share(parallel ? 2u : 1u, (parallel && second) ? 1u : 0u, std::move(before_first));
}

void TurnBudget::include_child(const TurnBudget& child, std::size_t slot) {
    const auto merged = child.total();
    child_slot(slot) += merged;
    // Propagate unpriced status from any child request without relaxing token limits.
    // 传递任意子代理请求的未定价标记，同时保持 token 上限不变。
    unpriced_ = unpriced_ || child.unpriced_ || merged.unpriced;
    pending_ = {};
    const auto used = total();
    overrun_ = overrun_ || child.overrun_ || used.tokens.input > limits_.input ||
               used.tokens.output > limits_.output || used.nanos > limits_.nano_usd;
}

void TurnBudget::include_child(const TurnBudget& child, bool second) {
    include_child(child, static_cast<std::size_t>(second ? 1u : 0u));
}

TurnBudget TurnBudget::summary_budget() const {
    if (summary_only_ || summary_.requests) throw std::logic_error("Only one summary request is allowed.");
    auto remaining = child_budget(false, false);
    remaining.summary_only_ = true;
    auto& limits = remaining.limits_;
    limits.nano_usd = std::min(limits.nano_usd, limits.summary_nano_usd);
    limits.per_request = std::min<std::uint64_t>(limits.per_request, 512);
    limits.output = std::min(limits.output, limits.per_request);
    limits.input = std::min<std::uint64_t>(limits.input, 16 * 1024);
    return remaining;
}

void TurnBudget::include_summary(const TurnBudget& summary) {
    const auto merged = summary.total();
    summary_ += merged;
    unpriced_ = unpriced_ || summary.unpriced_ || merged.unpriced;
    summary_overrun_ = summary_overrun_ || summary.overrun_;
    pending_ = {};
    const auto used = total();
    // Charge the full amount, but report a summary-only cap separately from shared limits.
    // 全额计入总账，摘要独立上限与共享上限分别报告。
    overrun_ = overrun_ || summary.out_of_range_ || used.tokens.input > limits_.input ||
               used.tokens.output > limits_.output || used.nanos > limits_.nano_usd;
}

BudgetSnapshot TurnBudget::summary_snapshot() const {
    return summary_.snapshot(summary_overrun_);
}

std::uint64_t TurnBudget::input_room() const {
    const auto used = total();
    if (overrun_ || used.tokens.input >= limits_.input || limits_.per_request < minimum_output ||
        used.tokens.output >= limits_.output || limits_.output - used.tokens.output < minimum_output)
        return 0;

    // Retain unconfirmed charges from both roles, then allow for the next model's minimum output.
    // 保留两个角色尚未确认的费用，再为下一模型的最小输出预留费用。
    if (active_.price.free() || active_.price.unpriced()) return limits_.input - used.tokens.input;
    if (used.nanos >= limits_.nano_usd) return 0;
    const auto balance = limits_.nano_usd - used.nanos;
    const auto capacity = [balance](Price price) -> std::uint64_t {
        if (price.output > balance / minimum_output) return 0;
        return (balance - minimum_output * price.output) / std::max(price.input, price.write);
    };
    const auto& price = active_.price;
    const auto room = std::min(limits_.input - used.tokens.input, capacity(price));
    if (!price.long_threshold || room <= price.long_threshold) return room;
    return std::min(room, std::max(price.long_threshold, capacity(tier(price, room))));
}

std::uint64_t TurnBudget::reserve(std::uint64_t input_estimate, std::optional<std::uint64_t> model_limit) {
    if (summary_only_ && total().requests) throw std::logic_error("Only one summary request is allowed.");
    if (overrun_) throw BudgetExceeded("Reported usage exceeded the budget. Stopping this turn.");
    if (model_limit && *model_limit < minimum_output)
        throw std::runtime_error("Model output limit must be at least 16 tokens.");
    const auto used = total();
    if (used.tokens.input >= limits_.input || input_estimate > limits_.input - used.tokens.input)
        throw BudgetExceeded("Turn input budget exceeded. Narrow the question or clear history.");
    if (used.tokens.output >= limits_.output || limits_.output - used.tokens.output < minimum_output)
        throw BudgetExceeded("Turn output budget exhausted.");

    // Never assume the next input is cached. Reduce the output cap to fit the balance.
    // 新请求一律按缓存未命中预留输入费用，再根据余额缩小输出上限。
    const auto price = tier(active_.price, input_estimate);
    auto output = std::min(limits_.per_request, limits_.output - used.tokens.output);
    if (model_limit) output = std::min(output, *model_limit);
    const auto cost_error = run_limited_ ? "Run cost budget exceeded. This request was not sent."
                                         : "Turn cost budget exceeded.";
    if (!price.free() && !price.unpriced()) {
        const auto input_rate = std::max(price.input, price.write);
        if (used.nanos >= limits_.nano_usd || input_estimate > (limits_.nano_usd - used.nanos) / input_rate)
            throw BudgetExceeded(cost_error);
        const auto balance = limits_.nano_usd - used.nanos - input_estimate * input_rate;
        output = std::min(output, balance / price.output);
    }
    if (output < minimum_output) throw BudgetExceeded(cost_error);

    if (before_first_) {
        before_first_();
        before_first_ = {};
    }
    reserved_ = active_;
    pending_ = {input_estimate, 0, output};
    has_retry_hold_ = false;
    auto& role = reserved_.subagent ? child_slot(0) : primary_;
    if (reserved_.price.unpriced()) {
        // Track unpriced usage explicitly so UIs never show $0.000 as a real price.
        // 显式记录未定价用量，避免界面把未知价格误显示为 $0.000。
        unpriced_ = true;
        role.unpriced = true;
    }
    role.tokens.input += input_estimate;
    role.tokens.output += output;
    pending_hold_ = {input_estimate, output, cost(pending_, reserved_.price)};
    role.reserved += pending_hold_;
    role.nanos += pending_hold_.nano_usd;
    ++role.requests;
    ++role.unconfirmed;
    return output;
}

// Only the current request can release its own hold. Previous unconfirmed amounts stay in the tally.
// 仅当前请求可释放自身预留，之前未确认的金额继续保留在汇总中。
void TurnBudget::replace_hold(ReservedUsage hold) {
    auto& held = (reserved_.subagent ? child_slot(0) : primary_).reserved;
    held.input -= pending_hold_.input;
    held.output -= pending_hold_.output;
    held.nano_usd -= pending_hold_.nano_usd;
    held += hold;
    pending_hold_ = hold;
}

void TurnBudget::check_partial_usage(std::uint64_t input, std::uint64_t output, std::uint64_t total) {
    // A partial report may increase the hold, but can never release it or earn a cache discount.
    // 不完整的报告只能增加预留额度，不能释放预留或抵扣缓存费用。
    if (!pending_.output) return;
    // The actual output cap may be smaller than the configured per-request limit.
    // 本次请求实际可用的输出额度可能低于配置的单次上限。
    if (total > pending_.output) input = std::max(input, total - pending_.output);
    adjust_pending(input, std::max(output, pending_.output), false);
}

void TurnBudget::hold_retry_input(std::uint64_t input) {
    if (!input || !pending_.output) return;
    const auto used = total();
    if (overrun_ || input > maximum_tokens || input > limits_.input - used.tokens.input)
        throw BudgetExceeded("Not enough input budget to retry the request.");
    const auto charge = cost({input, 0, 0}, reserved_.price);
    if (charge > limits_.nano_usd - used.nanos)
        throw BudgetExceeded("Not enough cost budget to retry the request.");
    auto& role = reserved_.subagent ? child_slot(0) : primary_;
    role.tokens.input += input;
    role.nanos += charge;
    role.reserved += {input, 0, charge};
    // All attempts share one request slot and one unconfirmed flag.
    // 同一次请求的所有尝试共用一个请求名额和一个待确认标记。
    has_retry_hold_ = true;
}

void TurnBudget::settle_output(std::uint64_t known_input, std::uint64_t output) {
    if (!output) return check_partial_usage(known_input, 0);
    adjust_pending(known_input, output, true);
}

void TurnBudget::adjust_pending(std::uint64_t known_input, std::uint64_t output, bool output_confirmed) {
    if (!pending_.output || !output) return;
    const bool over_cap = output > pending_.output;
    const auto input = std::max(known_input, pending_.input);
    if (input > maximum_tokens || output > maximum_tokens) out_of_range_ = true;
    if (input <= maximum_tokens && output <= maximum_tokens) {
        auto& role = reserved_.subagent ? child_slot(0) : primary_;
        role.nanos -= cost(pending_, reserved_.price);
        role.tokens.input += input - pending_.input;
        role.tokens.output = role.tokens.output - pending_.output + output;
        pending_.input = input;
        pending_.output = output;
        const auto charge = cost(pending_, reserved_.price);
        role.nanos += charge;
        // A final output count uses the same estimated tier as its still-reserved input.
        // 已确认的输出与仍在预留的输入使用同一估算费率档位。
        if (output_confirmed) replace_hold({input, 0, cost({input, 0, 0}, reserved_.price)});
        else replace_hold({input, output, charge});
    }
    const auto used = total();
    if (over_cap || input > limits_.input || used.tokens.input > limits_.input ||
        used.tokens.output > limits_.output || used.nanos > limits_.nano_usd) {
        overrun_ = true;
        throw BudgetExceeded("Reported usage exceeded the budget. Stopping this turn.");
    }
}

void TurnBudget::release_pending() noexcept {
    // Only release an unsettled hold; settled requests leave pending_.output at zero.
    // 仅释放尚未结算的预留；已结算请求的 pending_.output 为零。
    if (!pending_.output) return;
    auto& role = reserved_.subagent ? child_slot(0) : primary_;
    role.tokens.input -= pending_.input;
    role.tokens.output -= pending_.output;
    role.nanos -= pending_hold_.nano_usd;
    role.reserved.input -= pending_hold_.input;
    role.reserved.output -= pending_hold_.output;
    role.reserved.nano_usd -= pending_hold_.nano_usd;
    if (!has_retry_hold_) {
        --role.requests;
        --role.unconfirmed;
    }
    pending_ = {};
    pending_hold_ = {};
}

void TurnBudget::settle(Usage actual, bool cache_reported) {
    // Ignore invalid counters. Bound arithmetic even if a gateway reports huge numbers.
    // 忽略无效计数。即使网关返回极大的数值，也要避免算术溢出。
    if (!pending_.output || !actual.input || actual.cached > actual.input ||
        actual.written.value_or(0) > actual.input - actual.cached ||
        actual.input > maximum_tokens || actual.output > maximum_tokens)
        return check_partial_usage(actual.input, actual.output);
    const bool over_cap = actual.output > pending_.output;
    // Reconcile only this request at its original rate, even if the next model is already selected.
    // 即使已选定下一模型，也仅按本次请求预留时的费率核算本次用量。
    auto& role = reserved_.subagent ? child_slot(0) : primary_;
    role.complete_cache_data = role.complete_cache_data && cache_reported;
    role.tokens.input = role.tokens.input - pending_.input + actual.input;
    role.tokens.output = role.tokens.output - pending_.output + actual.output;
    role.tokens.cached += actual.cached;
    role.nanos = role.nanos - cost(pending_, reserved_.price) + cost(actual, reserved_.price);
    replace_hold({});
    if (!has_retry_hold_) --role.unconfirmed;
    pending_ = {};
    const auto used = total();
    if (over_cap || used.tokens.input > limits_.input || used.tokens.output > limits_.output ||
        used.nanos > limits_.nano_usd) {
        overrun_ = true;
        throw BudgetExceeded("Reported usage exceeded the budget. Stopping this turn.");
    }
}

} // namespace mint（命名空间结束）
