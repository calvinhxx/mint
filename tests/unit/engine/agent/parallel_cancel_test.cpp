#include "agent/agent.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
using namespace mint;
using namespace std::chrono_literals;

enum class Stop { Caller, Worker, Error };

using mint::test::check;

void interrupt_reads(Stop source) {
    const auto caller = std::this_thread::get_id();
    std::atomic<int> entered{}, stopped{}, exited{}, queued{}, writes{}, finished{};
    std::atomic<bool> wrong_thread{}, signalled{};
    int requests = 0;
    ToolRegistry tools;
    tools.add_cancellable(
        {.name = "read", .description = "Read one page",
         .parameters = {{"page", ParameterType::String, "Page name"}}, .reusable = true, .parallel = true},
        [&](const ToolArguments& args, const auto& cancelled) -> std::string {
            const auto& page = std::get<std::string>(args.at("page"));
            if (page == "queued") {
                ++queued;
                return "unexpected";
            }
            struct OnExit {
                std::atomic<int>& count;
                ~OnExit() { ++count; }
            } guard{exited};

            // Neither read can finish before both have entered. Bound the wait if scheduling breaks.
            // 两次读取都开始后才能结束。限制等待时间，避免调度异常导致测试挂起。
            ++entered;
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            while (std::chrono::steady_clock::now() < deadline) {
                if (page == "second" && entered == 2) {
                    if (source == Stop::Worker) throw Cancelled{};
                    if (source == Stop::Error) throw std::logic_error("read fault");
                }
                try {
                    check_cancelled(cancelled);
                } catch (const Cancelled&) {
                    ++stopped;
                    throw;
                }
                std::this_thread::yield();
            }
            throw std::logic_error("Parallel reads did not stop");
        });
    tools.add_write({"write", "Change a file", {}}, [&](const auto&, const auto&) {
        ++writes;
        return "unexpected";
    });
    Agent agent(tools, [&](const Turn&) -> ModelReply {
        if (++requests > 1) return {"unexpected", {}, {}};
        return {"", {{"a", "read", {{"page", "first"}}},
                     {"b", "read", {{"page", "second"}}},
                     {"c", "read", {{"page", "queued"}}},
                     {"d", "write", {}}}, {}};
    }, {.tool_finished = [&](auto, const auto&, const auto&) { ++finished; }},
       {.max_parallel_reads = 2});

    Session session;
    session.remember("previous", "kept");
    const auto cancelled = [&] {
        if (std::this_thread::get_id() != caller) wrong_thread = true;
        // A single positive poll must stop both readers, even if later polls return false.
        // 即使后续轮询返回假，单次取消信号也必须使两次读取全部停止。
        return source == Stop::Caller && entered == 2 && !signalled.exchange(true);
    };
    bool propagated = false;
    try {
        agent.ask(session, "cancel these reads", {.cancelled = cancelled});
    } catch (const Cancelled&) {
        propagated = source != Stop::Error;
    } catch (const std::logic_error& error) {
        propagated = source == Stop::Error && std::string_view(error.what()) == "read fault";
    }
    check(propagated, "Lost the original cancellation or worker failure");
    check(!wrong_thread, "A worker polled the caller's cancellation callback");
    check(entered == 2 && exited == 2, "Reads outlived the turn");
    check(stopped == (source == Stop::Caller ? 2 : 1), "Other reads did not observe cancellation");
    check(!queued && !writes && !finished, "Cancelled batch ran later tools or published results");
    check(requests == 1 && session.history().size() == 2 && session.history().back().content == "kept",
          "Interrupted turn called the model again or changed session history");
}
} // namespace（匿名命名空间）

int main() {
    interrupt_reads(Stop::Caller);
    interrupt_reads(Stop::Worker);
    interrupt_reads(Stop::Error);
}
