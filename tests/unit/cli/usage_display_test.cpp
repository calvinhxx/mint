#include "cli/display.h"
#include "inference/usage.h"
#include "support/check.h"

#include <string>

namespace {
using namespace mint;
using mint::test::check;

void mixed_prices(bool settle_main) {
    TurnBudget budget({.per_request = 200, .nano_usd = 2'000'000, .price = {2000, 500, 4000}});
    budget.reserve(100);
    if (settle_main) budget.settle({80, 40, 20}, true);
    budget.select_price({500, 0, 1000}, true);
    if (settle_main) {
        budget.reserve(2000);
        budget.settle({1600, 600, 80}, true);
    } else {
        budget.reserve(100);
        budget.settle({100, 100, 10}, true);
    }
    const auto text = format_usage({budget, {}, "parent", {"child", ""}}, 8);
    if (settle_main) {
        check(text == "Total  Requests 2/8  Input 1680/100000  Cached 640 (38.1%)  Output 100/8192"
                      "  Est. $0.000760/$0.002000\n"
                      "  Main parent  Requests 1  Input 80  Cached 40 (50.0%)  Output 20  Est. $0.000180\n"
                      "  Subagent child  Requests 1  Input 1600  Cached 600 (37.5%)  Output 80  Est. $0.000580\n"
                      "  Includes 1 subagent request.\n");
    } else {
        check(text.starts_with("Total  Requests 2/8  [usage unconfirmed]\n"
                               "  Input 200/100000 (100 confirmed + 100 reserved)  Cached n/a\n"
                               "  Output 210/8192 (10 confirmed + 200 reserved)\n"
                               "  Confirmed est. $0.000010  Reserved $0.001000  Limit $0.002000\n"));
        check(text.find("Reserved $0.001000  [usage unconfirmed]") != text.npos);
        check(text.find("Cached 100 (100.0%)") != text.npos);
    }
}

void reservations() {
    TurnBudget budget({.per_request = 16, .input = 1000, .output = 32});
    budget.reserve(800);
    check(format_usage({budget, {}, "local", {}}, 8) ==
          "local  Requests 1/8  [usage unconfirmed]\n"
          "  Reserved Input 800/1000  Cached n/a  Reserved Output 16/32\n"
          "  Reserved $0.000672  Limit $0.150000\n");
    TurnBudget partial({.per_request = 100, .price = {1000, 100, 2000, 1500, 150}});
    partial.reserve(100);
    partial.settle_output(200, 10);
    const auto text = format_usage({partial, {}, "main", {}}, 8);
    check(text.find("Reserved Input 200/100000  Cached n/a\n  Confirmed Output 10/8192") != text.npos);
    check(text.find("Confirmed est. $0.000030  Reserved $0.000600") != text.npos);
}

void rounding() {
    // Round the rendered amount up once, leaving the underlying ledger untouched.
    // 仅在显示时对金额向上取整，保持底层账本的精度。
    TurnBudget budget({.input = 1000000, .price = {100, 10, 500, 125, 272000}});
    budget.reserve(300000);
    budget.settle({272001, 1, 100, 0}, true);
    check(format_usage({budget, {}, "main", {}}, 8).find("Est. $0.054476/") != std::string::npos);
    check(budget.snapshot().nano_usd == 54'475'020);
}
} // namespace（匿名命名空间）

int main() {
    mixed_prices(true);
    mixed_prices(false);
    reservations();
    rounding();
}
