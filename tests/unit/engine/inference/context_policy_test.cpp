#include "core/session.h"
#include "inference/context_policy.h"
#include "support/check.h"

#include <algorithm>
#include <string>

namespace {
using namespace mint;
using mint::test::check;

void window_policy() {
    const auto policy = context_policy({8192, 6000, 512}, 4096);
    check(policy.capacity == 6000 && policy.reserve == 512 && policy.trigger == 4800 &&
          policy.target == 3000 && !policy.fallback, "Input and output caps ignored");
    const auto small = context_policy({4096}, 4096);
    check(small.reserve == 1024 && small.capacity == 3072, "Small window lost all input capacity");
    check(context_policy({}, 4096).fallback, "Unknown model claimed exact limits");
    check(context_policy({0, 8000}, 1024).capacity == 8000, "Input cap counted output twice");
    Session chat;
    for (int i = 0; i < 5; ++i) chat.remember(std::string(1500, 'a'), std::string(1500, 'b'));
    check(archive_count(chat.history(), policy, 4799, false) == 0, "Compacted below threshold");
    check(archive_count(chat.history(), policy, 4800, false) == 2, "Did not drain to target");
    check(archive_count(chat.history(), policy, 9000, false) == 4, "Did not protect newest pair");
    check(archive_count(chat.history(), context_policy({64000}, 4096), 9000, false) == 0,
          "Large model inherited a small window");
}

} // namespace（匿名命名空间）

int main() {
    window_policy();
}
