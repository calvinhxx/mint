#include "common/usage.h"
#include "support/check.h"

#include <nlohmann/json.hpp>

namespace {
using namespace mint;
using Json = nlohmann::json;

using mint::test::check;

BudgetSnapshot account(Api api, const Json& counters, bool complete = true, bool has_output = true) {
    TurnBudget budget({.price = {1000, 100, 2000, 1500}});
    budget.reserve(256);
    account_openai_usage({{"usage", counters}}, budget, api, complete, has_output);
    return budget.snapshot();
}

void protocol_counts(Api api) {
    const bool chat = api == Api::ChatCompletions;
    const auto input = chat ? "prompt_tokens" : "input_tokens";
    const auto output = chat ? "completion_tokens" : "output_tokens";
    const auto prompt = chat ? "prompt_tokens_details" : "input_tokens_details";
    const auto completion = chat ? "completion_tokens_details" : "output_tokens_details";
    Json usage{{input, 100u}, {output, 15u}, {"total_tokens", 115u},
               {prompt, {{"cached_tokens", 40u}, {"cache_write_tokens", 10u}}},
               {completion, {{"reasoning_tokens", 5u}}}};
    const auto confirmed = account(api, usage);
    check(confirmed.requests == 1 && confirmed.input == 100 && confirmed.output == 15 &&
          confirmed.cached == 40 && confirmed.cache_complete && !confirmed.unconfirmed);
    // Chat does not report cache writes. Unknown writes retain the more conservative rate.
    // Chat 不报告缓存写入量，未知的写入按更保守的费率计算。
    check(confirmed.nano_usd == (chat ? 124000u : 99000u));
    const auto held = account(api, nullptr);
    check(held.unconfirmed == 1 && held.reserved.input == 256);
    check(account(api, usage, false) == held);
    for (const auto& bad : {Json(nullptr), Json(-1), Json("40"), Json(101u)}) {
        auto malformed = usage;
        malformed[prompt]["cached_tokens"] = bad;
        check(account(api, malformed) == held);
    }
    usage["total_tokens"] = 116u;
    check(account(api, usage) == held);
    usage.erase("total_tokens");
    usage[completion]["reasoning_tokens"] = 16u;
    check(account(api, usage) == held);
    usage.erase(completion);
    usage[output] = 0u;
    check(account(api, usage) == held);
    check(!account(api, usage, true, false).unconfirmed);
}
} // namespace（匿名命名空间）

int main() {
    const auto usage = Json::parse(R"({"valid":0,"negative":-1,"text":"0"})");
    check(token_count(usage, "valid") == 0);
    check(!token_count(usage, "negative") && !token_count(usage, "text") && !token_count(usage, "missing"));
    protocol_counts(Api::Responses);
    protocol_counts(Api::ChatCompletions);
}
