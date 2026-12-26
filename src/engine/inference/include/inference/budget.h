#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <vector>

namespace mint {

struct BudgetExceeded : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Integer nanodollars per token, at the standard GPT-5.4 mini rates.
// 按 GPT-5.4 mini 标准费率计价，每个 token 的单价用整数纳美元表示。
struct Price {
    static constexpr std::uint64_t maximum_rate = 10'000'000;
    std::uint64_t input = 750;
    std::uint64_t cached = 75;
    std::uint64_t output = 4500;
    // Zero uses the ordinary input rate for cache writes.
    // 零表示缓存写入按普通输入费率结算。
    std::uint64_t write = 0;
    std::uint64_t long_threshold = 0;
    std::uint64_t long_input_multiplier = 2;
    std::uint64_t long_output_percent = 150;
    bool unknown = false;

    static constexpr Price unknown_rate() noexcept { return {0, 0, 0, 0, 0, 2, 150, true}; }
    bool free() const { return !unknown && !input && !cached && !output && !write; }
    bool unpriced() const noexcept { return unknown; }
    bool valid() const;
};

struct BudgetLimits {
    std::uint64_t per_request = 4096;
    std::uint64_t input = 100000;
    std::uint64_t output = 8192;
    std::uint64_t nano_usd = 150000000;
    Price price{};
    std::uint64_t summary_nano_usd = 10'000'000;
};

struct Usage {
    std::uint64_t input = 0;
    std::uint64_t cached = 0;
    std::uint64_t output = 0;
    std::optional<std::uint64_t> written = std::nullopt;
};

// The portion of the budget still held for missing provider usage.
// 因缺少服务端用量信息而仍在预留的预算部分。
struct ReservedUsage {
    std::uint64_t input = 0;
    std::uint64_t output = 0;
    std::uint64_t nano_usd = 0;

    ReservedUsage& operator+=(const ReservedUsage& other) noexcept;
    bool operator==(const ReservedUsage&) const = default;
};

// Totals include outstanding reservations. Cached tokens are known hits, even for partial reports.
// 汇总包含尚未结算的预留。即使用量报告不完整，也保留已确认的缓存命中数。
struct BudgetSnapshot {
    std::size_t requests = 0;
    std::size_t unconfirmed = 0;
    std::uint64_t input = 0;
    std::uint64_t cached = 0;
    std::uint64_t output = 0;
    std::uint64_t nano_usd = 0;
    bool cache_complete = false;
    bool overrun = false;
    ReservedUsage reserved{};
    bool unpriced = false;

    bool has_confirmed_usage() const { return input > reserved.input || output > reserved.output; }
    // Advisory only. Forecast similar requests without assuming another cache hit.
    // 仅供调度参考。按相似请求预测，不假定下次仍命中缓存。
    std::size_t estimate_requests(const BudgetLimits& limits, std::uint64_t prompt, std::uint64_t completion) const;
    BudgetSnapshot& operator+=(const BudgetSnapshot& other) noexcept;
    bool operator==(const BudgetSnapshot&) const = default;
};

class TurnBudget {
public:
    static constexpr std::uint64_t minimum_output = 16;
    static constexpr std::size_t request_framing = 256;
    static constexpr std::uint64_t maximum_tokens = 1'000'000'000;
    explicit TurnBudget(BudgetLimits limits = {}, std::optional<std::uint64_t> run_balance = {});

    // Select the rate for the next request. Previous charges keep their original rates.
    // 选择下一次请求使用的费率，先前的费用保留原费率。
    void select_price(Price price, bool subagent);
    // Workers draw from a fixed share. Only the parent can merge the charges after joining.
    // 工作线程只使用分配好的额度。所有工作线程退出后，由主代理合并费用。
    TurnBudget child_budget_share(std::size_t workers, std::size_t slot_index,
                                  std::function<void()> before_first = {}) const;
    TurnBudget child_budget(bool parallel, bool second, std::function<void()> before_first = {}) const;
    void include_child(const TurnBudget& child, bool second);
    void include_child(const TurnBudget& child, std::size_t slot);
    // Spend only the balance after the answer. The summary total is a subset of the question total.
    // 摘要仅使用回答后的余额，摘要费用已包含在本轮总额中。
    TurnBudget summary_budget() const;
    void include_summary(const TurnBudget& summary);
    BudgetSnapshot summary_snapshot() const;

    // Maximum next input estimate, including framing, without making a reservation.
    // 返回下一次请求可用的最大输入估算值，包含协议余量，不实际预留额度。
    std::uint64_t input_room() const;

    // A model limit can only reduce this request's reservation. It never changes later requests.
    // 模型上限只能缩小本次请求的预留，不会改变后续请求的额度。
    std::uint64_t reserve(std::uint64_t input_estimate, std::optional<std::uint64_t> model_limit = {});
    void check_partial_usage(std::uint64_t input, std::uint64_t output, std::uint64_t total = 0);
    // Keep a failed attempt's input separate from the reservation reused by the next attempt.
    // 单独保留失败尝试的输入用量，下一次尝试继续使用原请求的预留。
    void hold_retry_input(std::uint64_t input);
    // A complete response can confirm output while a missing cache count leaves input uncertain.
    // 完整响应可确认输出量，但缓存计数缺失时仍需保留输入预留。
    void settle_output(std::uint64_t known_input, std::uint64_t output);
    // Release the active pending reservation after a confirmed non-billed pre-inference rejection.
    // 在确认请求未被计费（如推理前 4xx 拒绝）后释放当前挂起预留。
    void release_pending() noexcept;
    void settle(Usage actual, bool cache_reported);
    BudgetSnapshot snapshot() const;
    // The child role aggregates all worker slots. Summary charges belong only to the turn total.
    // 子代理角色汇总全部工作槽位，摘要费用仅计入整轮总额。
    BudgetSnapshot role_snapshot(bool subagent) const;
    BudgetSnapshot child_snapshot(bool second) const;
    BudgetSnapshot child_snapshot(std::size_t slot) const;
    bool unpriced() const noexcept { return unpriced_; }
    const BudgetLimits& limits() const { return limits_; }
    std::size_t requests(bool subagent) const;
    std::uint64_t output_limit() const { return limits_.per_request; }
    std::uint64_t cost_limit() const { return limits_.nano_usd; }

private:
    struct Tally {
        Usage tokens;
        std::uint64_t nanos = 0;
        std::size_t requests = 0;
        std::size_t unconfirmed = 0;
        bool complete_cache_data = true;
        bool unpriced = false;
        ReservedUsage reserved{};
        BudgetSnapshot snapshot(bool overrun = false) const;
        Tally& operator+=(const Tally& other);
    };
    struct Rate {
        Price price;
        bool subagent = false;
    };

    Tally total() const;
    Tally& child_slot(std::size_t slot);
    void replace_hold(ReservedUsage hold);
    void adjust_pending(std::uint64_t known_input, std::uint64_t output, bool output_confirmed);
    BudgetLimits limits_;
    Tally primary_{};
    std::vector<Tally> children_;
    Tally summary_{};
    bool summary_overrun_ = false;
    bool summary_only_ = false;
    Rate active_;
    Rate reserved_;
    Usage pending_;
    ReservedUsage pending_hold_;
    bool has_retry_hold_ = false;
    std::function<void()> before_first_;
    bool overrun_ = false;
    bool out_of_range_ = false;
    bool run_limited_ = false;
    bool unpriced_ = false;
};

} // namespace mint（命名空间结束）
