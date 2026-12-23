#include "core/session.h"
#include "support/check.h"

#include <algorithm>
#include <stdexcept>
#include <string>

namespace {
using namespace mint;
using mint::test::check;

void history_window() {
    Session session;
    check(session.history().empty(), "New session contains history");
    for (std::size_t count = 1; count <= 32; ++count) {
        session.remember("q" + std::to_string(count), "a" + std::to_string(count));
        const auto& history = session.history();
        const auto kept = count;
        check(history.size() == 2 * kept, "Incorrect number of retained messages");
        check(session.summary().exchanges() == count - kept, "Incorrect number of summarized exchanges");
        for (std::size_t i = 0; i < kept; ++i) {
            const auto index = std::to_string(count - kept + i + 1);
            const auto& question = history[2 * i];
            const auto& answer = history[2 * i + 1];
            check(question.role == "user" && question.content == "q" + index, "Wrong question in history");
            check(answer.role == "assistant" && answer.content == "a" + index, "Wrong answer in history");
        }
    }
    session.archive(21);
    check(session.summary().exchanges() == 21 && session.history().size() == 22 &&
          session.history().front().content == "q22", "Batch lost or reordered exchanges");
    try {
        session.archive(11);
        throw std::logic_error("Archived the current exchange");
    } catch (const std::invalid_argument&) {}
}

void storage_limit() {
    Session chat;
    chat.remember("question", "answer");
    check(storage_archive_count(chat.history()) == 0, "Small chat hit storage guard");
    Session storage;
    for (int i = 0; i < 8; ++i) storage.remember("large", std::string(230000, '"'));
    check(storage_archive_count(storage.history()) == 4, "Did not account for escaped snapshot bytes");
    Session oversized;
    oversized.remember("old", "pair");
    oversized.remember("latest", std::string(3300000, 'x'));
    check(storage_archive_count(oversized.history()) == 1, "Storage guard dropped newest exchange");
}

void plan_and_reset() {
    Session session;
    check(session.plan().empty(), "New session contains a plan");
    TaskPlan plan;
    plan.update({{"Inspect", "in_progress"}, {"Verify", "pending"}}, "");
    plan.record(false, false);
    session.set_plan(plan);

    // Updating the original plan or evicting an exchange must leave the stored plan intact.
    // 修改原计划或淘汰旧问答时，会话保存的计划应保持不变。
    plan.record(true, false);
    for (std::size_t i = 0; i <= Session::max_exchanges; ++i) session.remember("ask", "answer");
    check(session.summary().exchanges() == Session::max_exchanges / 2, "Storage guard did not drain a batch");
    const auto& step = session.plan().steps().at(0);
    check(step.step == "Inspect" && step.ok == 1 && step.failed == 0, "Session lost its plan snapshot");
    session.set_plan(plan);
    check(session.plan().steps().at(0).failed == 1, "Replacing the plan lost its counters");

    session.clear();
    check(session.summary().empty() && !session.summary().exchanges(), "Clear retained old excerpts");
    check(session.history().empty() && session.plan().empty(), "Clear retained history or plan");
    session.remember("new", "reply");
    check(session.history().size() == 2 && session.history().front().content == "new" && session.plan().empty(),
          "Session retained stale state after reset");
}

void rewind_history() {
    Session session;
    mint::test::expect_error([&] { static_cast<void>(session.rewind(1)); });
    session.remember("q1", "a1");
    TaskPlan plan;
    plan.update({{"first", "in_progress"}}, "");
    session.set_plan(plan);
    session.remember("q2", "a2");
    plan.update({{"second", "in_progress"}}, "");
    session.set_plan(plan);
    session.remember("q3", "a3");
    session.await_approval(true);
    session.pause({"q3", {}, {}, 0, 0, false});
    try {
        static_cast<void>(session.rewind(0));
        throw std::logic_error("Accepted zero rewind count");
    } catch (const std::invalid_argument&) {}
    mint::test::expect_error([&] { static_cast<void>(session.rewind(4)); });
    check(session.rewind(2) == 1, "Wrong remaining count after rewind");
    check(session.history().size() == 2 && session.history()[0].content == "q1" &&
          session.history()[1].content == "a1", "Rewind dropped wrong exchanges");
    check(!session.awaiting_approval() && !session.paused(), "Rewind kept approval or paused state");
    check(session.plan().steps().at(0).step == "first", "Wrong plan after rewind");
    check(session.rewind(1) == 0 && session.history().empty() && session.plan().empty(), "Rewind to empty failed");
}
} // namespace（匿名命名空间）

int main() {
    history_window();
    storage_limit();
    plan_and_reset();
    rewind_history();
}
