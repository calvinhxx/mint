#include "runtime/agent_runtime.h"
#include "core/cancellation.h"
#include "support/check.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
using namespace mint;

// Reserving 40 tokens for output leaves 120 usable tokens and a 96-token trigger.
// 预留 40 个输出 token 后，输入容量为 120 个 token，触发阈值为 96 个 token。
constexpr ModelWindow small_window{160, 0, 0};

using mint::test::check;

struct LocalProvider final : Provider {
    explicit LocalProvider(std::string name = "test", std::string base = "local", std::string api = "local",
                           Price price = {}, ModelWindow window = {})
        : Provider({std::move(name), std::move(base), price, {}, window}), protocol_(std::move(api)) {}
    std::string_view protocol() const override { return protocol_; }
    void preflight() const override {}
    ContextReport take_context() override {
        const auto report = std::exchange(context, ContextReport{});
        if (std::exchange(fail_context, false)) throw std::runtime_error("report unavailable");
        return report;
    }

    ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t) override {
        if (turn.summarizing && fail_summary) throw std::runtime_error("Summary unavailable");
        budget.reserve(100);
        context.bytes += 100;
        if (turn.summarizing) {
            check(turn.messages.size() == 1 && turn.tools.empty() && turn.steps.empty() &&
                  turn.project_instructions.empty() && turn.summary.empty() && !turn.text_delta && turn.answer_only,
                  "Summary received live turn state");
            context.bytes = 900;
            if (cancel_summary) throw Cancelled{};
            budget.settle({80, 30, 20}, true);
            return {"Summary for next turn", {}, {}};
        }
        const auto& question = turn.messages.back().content;
        fail_context = question == "no report";
        if (question == "fail") throw std::runtime_error("offline");
        if (question == "interrupt") throw Cancelled{};
        budget.settle({reported_input, 0, question == "overrun" ? 17u : 10u}, true);
        if (question == "plan" && turn.steps.empty()) {
            const ToolBox<ToolArray> steps(ToolArray{{ToolBox<ToolObject>(ToolObject{{{"step", "Verify"}, {"status", "in_progress"}}})}});
            ToolCall update{"p", "update_plan", {{"steps", steps}}};
            return {"", {update}, {}};
        }
        if (turn.text_delta) turn.text_delta("done");
        return {"done", {}, {}};
    }
    ContextReport context;
    std::uint64_t reported_input = 100;
    bool fail_context = false;
    bool cancel_summary = false;
    bool fail_summary = false;
    std::string protocol_;
};

ModelRouter models(Price price = {}, ModelWindow window = {}) {
    return ModelRouter(std::make_unique<LocalProvider>("test", "local", "local", price, window), nullptr, {}, 8192);
}

void check_usage(const AgentRuntime& runtime, std::size_t requests) {
    const auto& usage = runtime.last_usage();
    check(usage && usage->budget.requests(false) == requests && usage->context.bytes == requests * 100,
          "Unexpected per-turn requests or context");
}

void anonymous_turns() {
    try {
        AgentRuntime invalid({}, models(), {.delegation = true});
        throw std::logic_error("Missing subagent provider accepted");
    } catch (const std::invalid_argument&) {}
    try {
        ModelRouter serial(std::make_unique<LocalProvider>(), std::make_unique<LocalProvider>(), {}, 8192);
        AgentRuntime invalid({}, std::move(serial), {.delegation = true, .parallel_subagents = true});
        throw std::logic_error("Missing second subagent provider accepted");
    } catch (const std::invalid_argument&) {}
    AgentRuntime runtime({}, models(), {.planning = true});
    check(!runtime.last_usage(), "New runtime already has usage");
    check(runtime.ask("  \n").status == TurnStatus::Failed, "Accepted a blank question");
    check_usage(runtime, 0);
    check(runtime.ask("stop", {.cancelled = [] { return true; }}).status == TurnStatus::Cancelled,
          "Pre-cancelled turn ran");
    check_usage(runtime, 0);
    const auto nested = runtime.ask("plan", {}, {.plan_updated = [&](const TaskPlan&) {
        runtime.ask("nested");
    }});
    check(nested.status == TurnStatus::Failed && runtime.state().session.history().empty(),
          "Nested turn ran from observer");
    check_usage(runtime, 1);
    bool stop = false;
    auto cancelled = runtime.ask("plan", {.cancelled = [&] { return stop; }},
                                 {.plan_updated = [&](const TaskPlan&) { stop = true; }});
    check(cancelled.status == TurnStatus::Cancelled && cancelled.answer.empty(), "Cancellation lost");
    check(runtime.state().session.plan().empty() && runtime.state().session.history().empty(),
          "Cancelled plan committed");
    check_usage(runtime, 1);

    // A callback can inspect a running conversation but cannot replace it midway.
    // 回调可查看正在执行的会话，但不得中途替换它。
    bool rejected = false;
    std::string preview;
    AgentEvents events;
    events.plan_updated = [&](const TaskPlan&) {
        try {
            runtime.clear();
        } catch (const std::logic_error&) {
            rejected = true;
        }
    };
    auto success = runtime.ask("plan", {.text_delta = [&](auto text) { preview += text; }}, events);
    check(rejected && success.status == TurnStatus::Completed && success.answer == "done",
          "Reentrant mutation or missing answer");
    check_usage(runtime, 2);
    auto failed = runtime.ask("fail");
    check(failed.status == TurnStatus::Failed && failed.error.find("offline") != std::string::npos,
          "Provider failure lost");
    check(runtime.state().session.history().size() == 2, "Failed exchange committed");
    check_usage(runtime, 1);
    check(runtime.ask("again").status == TurnStatus::Completed && preview == "done", "Preview leaked");
    check_usage(runtime, 1);
    runtime.clear();
    check(!runtime.last_usage() && runtime.state().session.history().empty(), "Clear left turn data");
}

struct MemoryStore final : SessionRepository {
    ConversationState open(const std::string& name, bool allow_new) const override {
        if (saved.name == name) return saved;
        if (!allow_new) throw std::runtime_error("not found");
        return {Session{}, name, 0};
    }
    void check_current(const ConversationState& state) const override {
        if (state.revision != saved.revision) throw std::runtime_error("stale");
    }
    void save(ConversationState& state, std::string name) const override {
        if (fail_save) throw std::runtime_error("conflict");
        state.name = std::move(name);
        ++state.revision;
        saved = state;
    }
    mutable ConversationState saved;
    bool fail_save = false;
};

void run_budget() {
    constexpr Price paid{1, 0, 2};
    auto store = std::make_unique<MemoryStore>();
    store->fail_save = true;
    AgentRuntime runtime({}, models(paid), {}, std::move(store), {}, 252);
    runtime.open("review", true);
    check(runtime.ask("first").status == TurnStatus::SaveFailed, "Expected a save conflict");
    check(runtime.run_usage().limit_nano_usd == 252 && runtime.run_usage().remaining_nano_usd() == 132,
          "Autosave failure refunded a completed request");

    // The remaining 132 nanodollars cover 100 input tokens and exactly 16 output tokens.
    // 剩余 132 纳美元恰好支持 100 个输入 token 和 16 个输出 token。
    check(runtime.ask("interrupt").status == TurnStatus::Cancelled, "Expected an in-flight cancellation");
    const auto charged = runtime.run_usage().budget;
    check(charged.requests == 2 && charged.unconfirmed == 1 && charged.nano_usd == 252 &&
          charged.reserved == ReservedUsage{100, 16, 132}, "Cancelled reservation lost or charged twice");
    runtime.clear();
    check(runtime.ask("blocked").status == TurnStatus::Failed && runtime.run_usage().budget == charged,
          "Clearing the chat reset the cap or a rejected request changed the ledger");
    check_usage(runtime, 0);
    runtime.replace_models(models({0, 0, 0}));
    check(runtime.ask("free").answered() && runtime.run_usage().budget.requests == 3 &&
          runtime.run_usage().budget.nano_usd == 252 && runtime.run_usage().remaining_nano_usd() == 0,
          "Exhausted paid budget blocked a free route or lost previous charges");

    AgentRuntime overrun({}, models(paid), {}, {}, {}, 132);
    check(overrun.ask("overrun").status == TurnStatus::Failed && overrun.run_usage().budget.nano_usd == 134 &&
          overrun.run_usage().remaining_nano_usd() == 0, "Reported overrun wrapped the remaining balance");
    check(overrun.ask("blocked").status == TurnStatus::Failed && overrun.run_usage().budget.requests == 1,
          "Another paid request started after an overrun");
}

void switch_models() {
    const auto routes = [](std::string base = "local", std::string protocol = "local",
                           std::string child_base = "child") {
        return ModelRouter(std::make_unique<LocalProvider>("new", base, protocol),
                           std::make_unique<LocalProvider>("worker", child_base), {}, 8192);
    };
    AgentRuntime runtime({}, {std::make_unique<LocalProvider>(), std::make_unique<LocalProvider>("old", "child"),
                              {}, 8192}, {.planning = true, .delegation = true}, std::make_unique<MemoryStore>());
    runtime.open("review", true);
    bool busy = false;
    const auto first = runtime.ask("plan", {}, {.plan_updated = [&](const TaskPlan&) {
        try {
            runtime.replace_models(routes());
        } catch (const std::logic_error&) {
            busy = true;
        }
    }});
    check(busy && first.answered(), "Allowed model replacement during inference");
    const auto reject = [&](ModelRouter other) {
        try {
            runtime.replace_models(std::move(other));
            throw std::logic_error("Accepted a different route");
        } catch (const std::invalid_argument&) {}
        check(runtime.models().primary().model == "test", "Rejected switch changed model");
    };
    reject(models());
    reject(routes("other"));
    reject(routes("local", "other"));
    reject(routes("local", "local", "other"));
    runtime.replace_models(routes());
    check(runtime.state().revision == 1 && runtime.state().session.history().size() == 2 &&
          !runtime.state().session.plan().empty(), "Model switch cleared session state");
    check(runtime.last_usage()->model == "test" && runtime.last_usage()->children[0] == "old",
          "Model switch relabeled past usage");
    check(runtime.ask("follow up").answered() && runtime.state().revision == 2 &&
          runtime.last_usage()->model == "new" && runtime.last_usage()->children[0] == "worker",
          "New route did not retain autosave or record its own usage");
}

struct FailingCheckpoint final : Checkpoints {
    bool fail = true;
    void begin_turn(EditJournal*) override {}
    std::string finish_turn() override {
        if (std::exchange(fail, false)) throw std::runtime_error("Checkpoint finalization failed");
        return {};
    }
    void clear() override {}
    CheckpointArchive archive() const override { return {}; }
    void restore(CheckpointArchive) override {}
    CheckpointArchive recover(CheckpointArchive, InterruptedTurn) const override { return {}; }
    CheckpointArchive recover_undo(CheckpointArchive, const UndoProgress&) const override { return {}; }
    bool dirty() const override { return false; }
    bool empty() const override { return true; }
    void saved() override {}
    std::string list() const override { return {}; }
    std::string diff(std::size_t, const std::vector<std::string>&) const override { return {}; }
    std::string undo(std::size_t, const std::function<bool(std::string_view)>&,
                     const std::function<bool()>&, const RecordUndo&, const UndoOptions&) override { return {}; }
};

void finish_failure() {
    AgentRuntime runtime({}, models({1, 0, 2}), {}, {}, {}, 240, std::make_shared<FailingCheckpoint>());
    std::vector<TurnFinished> finished;
    auto observer = runtime.subscribe([&](const RuntimeEvent& event) {
        if (auto end = std::get_if<TurnFinished>(&event.data)) finished.push_back(*end);
    });
    const auto first = runtime.ask("first");
    check(first.answer == "done" && first.status == TurnStatus::SaveFailed &&
          first.error == "Checkpoint finalization failed", "Lost answer or finalization failure");
    check(finished.size() == 1 && finished[0].status == first.status && finished[0].budget.nano_usd == 120 &&
          runtime.run_usage().remaining_nano_usd() == 120, "Missing terminal charge");
    check(runtime.ask("next").status == TurnStatus::Failed && finished.size() == 2 &&
          !finished.back().budget.requests && runtime.run_usage().budget.requests == 1,
          "Failed turn budget leaked or was reused");
}

void summary_failure_before_reservation() {
    auto provider = std::make_unique<LocalProvider>("main", "local", "local", Price{1, 0, 2}, small_window);
    provider->fail_summary = true;
    AgentRuntime runtime({}, ModelRouter(std::move(provider), nullptr, {}, 8192));
    check(runtime.ask("first").answered() && runtime.ask("second", {.semantic_summary = true}).answered(),
          "Failed summary hid the answer");
    check(runtime.last_usage()->summary_status == SummaryStatus::Failed && !runtime.run_usage().summaries.requests,
          "Summary setup failure mislabeled as a budget rejection");
}

void profile_summary_limit() {
    AgentRuntime runtime({}, models({}, small_window));
    check(runtime.ask("first").answered());
    std::size_t announced = 0;
    const auto subscription = runtime.subscribe([&](const RuntimeEvent& event) {
        if (const auto* start = std::get_if<TurnStarted>(&event.data)) announced = start->max_steps;
    });
    TurnOptions options{.semantic_summary = true};
    options.active_agent.emplace().max_steps = 1;
    check(runtime.ask("second", options).answered());
    check(announced == 1 && runtime.last_usage()->step_limit == 1);
    check(runtime.last_usage()->summary_status == SummaryStatus::SkippedLimit &&
          runtime.last_usage()->budget.snapshot().requests == 1 && !runtime.run_usage().summaries.requests);
}

void semantic_charges() {
    auto provider = std::make_unique<LocalProvider>("main", "local", "local", Price{1, 0, 2}, small_window);
    auto& backend = *provider;
    AgentRuntime runtime({}, ModelRouter(std::move(provider), nullptr, {}, 8192), {}, {}, {}, 4000);
    std::size_t events = 0;
    ExecutionStatus last = ExecutionStatus::Failed;
    const auto subscription = runtime.subscribe([&](const RuntimeEvent& event) {
        if (const auto* summary = std::get_if<SemanticSummaryFinished>(&event.data)) {
            ++events;
            last = summary->status;
        }
    });
    std::string stream;
    const TurnOptions options{.text_delta = [&](auto text) { stream += text; }, .semantic_summary = true};
    // Each request reserves 100 input tokens. Only the confirmed occupancy should trigger compaction.
    // 每次请求都预留 100 个输入 token，只有确认的占用量达到阈值才应触发压缩。
    backend.reported_input = 20;
    for (const auto* question : {"one", "two", "tri"})
        check(runtime.ask(question, options).answered(), "Initial question failed");
    check(events == 0 && !runtime.run_usage().summaries.requests, "Premature summary");
    stream.clear();
    backend.reported_input = 100;
    const auto answer = runtime.ask("now", options);
    check(answer.answered() && answer.answer == "done" && stream == "done", "Summary leaked into main answer");
    check(events == 1 && last == ExecutionStatus::Succeeded, "Missing summary event");
    check_usage(runtime, 1);
    check(runtime.last_usage()->summary_status == SummaryStatus::Updated &&
          runtime.last_usage()->budget.snapshot().requests == 2 &&
          runtime.run_usage().summaries.nano_usd == 90, "Summary missing from usage");
    check(runtime.state().session.summary().semantic_through() == 3 &&
          runtime.state().session.history().size() == 2 &&
          runtime.state().session.history().front().content == "now", "Wrong batch or retained exchange");

    // One tiny pair cannot justify another paid call, even with the same high reported usage.
    // 即便上报用量仍然很高，只有一轮很短的问答可供压缩时也不再付费调用模型。
    check(runtime.ask("more", options).answered() && events == 1 &&
          runtime.last_usage()->summary_status == SummaryStatus::None &&
          runtime.run_usage().summaries.requests == 1, "Repeated pressure caused back-to-back summaries");

    // Cancelling after the summary reservation must preserve both the answer and the full pending charge.
    // 摘要预留后取消，须保留已完成的正常回答和完整的未确认预留费用。
    backend.cancel_summary = true;
    check(runtime.ask("cancel", options).answered(), "Summary cancellation lost the main answer");
    check(events == 2 && last == ExecutionStatus::Cancelled &&
          runtime.last_usage()->summary_status == SummaryStatus::Cancelled, "Summary cancellation lost");
    check_usage(runtime, 1);
    check(runtime.state().session.summary().semantic_through() == 3 &&
          runtime.state().session.summary().exchanges() == 5, "Cancellation changed the previous note");
    const auto& run = runtime.run_usage();
    check(run.summaries.requests == 2 && run.summaries.unconfirmed == 1 &&
          run.summaries.reserved == ReservedUsage{100, 512, 1124}, "Missing summary reservation");
    check(run.budget.requests == 8 && run.budget.nano_usd == 3 * 40 + 3 * 120 + 90 + 1124 &&
          run.remaining_nano_usd() == 2306, "Wrong combined run balance");
    runtime.clear();
    check(runtime.ask("fresh", options).answered() && !runtime.state().session.summary().exchanges(),
          "Fresh session retained old summary");
    check(runtime.run_usage().summaries.requests == 2 && runtime.run_usage().budget.requests == 9,
          "Session change reset run charges");
    check_usage(runtime, 1);
}

void summary_changes() {
    auto storage = std::make_unique<MemoryStore>();
    auto& store = *storage;
    AgentRuntime runtime({}, models(), {.planning = true}, std::move(storage));
    runtime.open("notes", true);
    check(!runtime.clear_summary() && !store.saved.revision, "Empty summary caused a write");
    check(runtime.ask("Decision: Keep the library offline.").answered(), "Missing first answer");
    runtime.replace_models(models({}, small_window));
    check(runtime.ask("plan").answered(), "Missing planned answer");
    const auto summary = runtime.state().session.summary().render();
    const auto revision = runtime.state().revision;
    const auto budget = runtime.run_usage().budget;
    check(!summary.empty() && !store.saved.session.plan().empty(), "Summary or plan missing");

    // A failed save must leave both the in-memory version and the stored version unchanged.
    // 保存失败时，内存版本和持久化版本都应保持不变。
    store.fail_save = true;
    try {
        runtime.clear_summary();
        throw std::logic_error("Expected a summary write conflict");
    } catch (const std::runtime_error&) {}
    check(runtime.state().session.summary().render() == summary && runtime.state().revision == revision &&
          store.saved.session.summary().render() == summary, "Summary lost on save failure");
    store.fail_save = false;
    check(runtime.clear_summary() && !runtime.clear_summary(), "Incorrect summary clear result");
    check(runtime.state().revision == revision + 1 && store.saved.revision == revision + 1 &&
          runtime.state().session.summary().empty() && store.saved.session.summary().empty(),
          "Cleared summary not persisted");
    check(store.saved.session.history().size() == 2 && store.saved.session.history().front().content == "plan" &&
          !store.saved.session.plan().empty(), "Clearing summary changed history or plan");
    check(runtime.run_usage().budget == budget, "Clearing summary consumed budget");
    check_usage(runtime, 2);
}

void stale_summary() {
    auto storage = std::make_unique<MemoryStore>();
    auto& store = *storage;
    AgentRuntime runtime({}, models({}, small_window), {}, std::move(storage));
    runtime.open("review", true);
    check(runtime.ask("first").answered(), "Failed to populate session");
    // Simulate another writer after the primary preflight but before a paid summary.
    // 模拟主请求检查通过后、付费摘要发出前，另一个进程修改了会话。
    const auto result = runtime.ask("conflict", {.text_delta = [&](auto) {
        ++store.saved.revision;
        store.fail_save = true;
    }, .semantic_summary = true});
    check(result.status == TurnStatus::SaveFailed && result.answer == "done" &&
          runtime.last_usage()->summary_status == SummaryStatus::SkippedStorage &&
          !runtime.run_usage().summaries.requests && runtime.run_usage().budget.requests == 2,
          "A stale saved conversation caused an extra summary request");
}

void manual_compaction() {
    for (const bool paid : {false, true}) {
        BudgetLimits limits;
        if (!paid) limits.summary_nano_usd = 0;
        AgentRuntime runtime({}, {std::make_unique<LocalProvider>(), nullptr, limits, 8192});
        check(runtime.ask(std::string(2400, 'x')).answered() && runtime.ask("latest").answered(),
              "Manual compaction fixture failed");
        const auto before = runtime.run_usage().budget;
        auto preview = runtime.preview_compaction(true);
        check(preview.eligible == 1 && preview.keeping == 1 && preview.semantic_eligible == paid &&
              runtime.run_usage().budget == before && runtime.state().session.history().size() == 4,
              "Preview mutated the session or usage");
        const auto result = runtime.compact_now(true);
        check(result.archived == preview.eligible && result.remaining == preview.keeping &&
              result.saved_tokens == preview.estimated_saved_tokens && result.saved_tokens > 0,
              "Compaction diverged from preview");
        const auto& session = runtime.state().session;
        check(session.history().size() == 2 && session.history().front().content == "latest" &&
              session.summary().exchanges() == 1, "Compaction lost the newest exchange");
        check(result.summary_status == (paid ? SummaryStatus::Updated : SummaryStatus::SkippedBudget),
              "Summary policy did not honor the cap");
        const auto usage = runtime.run_usage();
        check(usage.summaries.requests == (paid ? 1u : 0u) &&
              usage.budget.requests == before.requests + usage.summaries.requests &&
              usage.budget.nano_usd == before.nano_usd + usage.summaries.nano_usd,
              "Manual summary was not charged exactly once");
        check(!runtime.compact_now(true).archived && runtime.run_usage().budget == usage.budget,
              "Recompacting the latest exchange issued another request");
    }
}

void named_turns() {
    auto storage = std::make_unique<MemoryStore>();
    auto& store = *storage;
    AgentRuntime runtime({}, models(), {.planning = true}, std::move(storage));
    runtime.open("review", true);
    check(runtime.ask("plan").status == TurnStatus::Completed && store.saved.revision == 1,
          "Initial answer was not saved");
    const auto initial = runtime.run_usage().budget;
    check(initial.requests == 2 && !runtime.run_usage().remaining_nano_usd(),
          "An uncapped runtime should still track both requests");
    ++store.saved.revision;
    check(runtime.ask("stale").status == TurnStatus::Failed, "Stale conversation accepted");
    check_usage(runtime, 0);
    runtime.open("review");
    check(!runtime.last_usage() && runtime.state().revision == 2, "Resume retained prior usage");
    check(runtime.run_usage().budget == initial, "Stale preflight or resume changed run charges");

    // Plan changes are transactional. An answer received before a write conflict remains recoverable.
    // 计划变更需原子提交。写入冲突前已经收到的回答仍可恢复。
    store.fail_save = true;
    try {
        runtime.clear_plan();
        throw std::logic_error("Expected a plan write conflict");
    } catch (const std::runtime_error&) {}
    check(!runtime.state().session.plan().empty() && runtime.state().revision == 2, "Plan lost");
    auto result = runtime.ask("next");
    check(result.status == TurnStatus::SaveFailed && result.answer == "done" && !result.error.empty(),
          "Save conflict hid a completed answer");
    check(result.session == "review" && result.save_failed && !result.saved_revision);
    check(runtime.state().name.empty() && runtime.state().revision == 0, "Autosave still active");
    check(store.saved.session.history().size() == 2, "Conflict overwrote saved history");
    check_usage(runtime, 1);
    store.fail_save = false;
    runtime.save("recovered");
    check(store.saved.name == "recovered" && store.saved.session.history().size() == 4,
          "Recovered conversation missing answer");
    check(runtime.clear_plan() && store.saved.session.plan().empty(), "Cleared plan not persisted");
    auto completed = runtime.ask("no report");
    check(completed.status == TurnStatus::Completed && runtime.last_usage()->context.unavailable &&
          runtime.last_usage()->budget.requests(false) == 1 && store.saved.session.history().size() == 6,
          "Optional context failure lost a completed turn");
    check(runtime.ask("stop", {.cancelled = [] { return true; }}).status == TurnStatus::Cancelled,
          "Cancellation lost after missing report");
    check_usage(runtime, 0);
}

void recover_guided_turn() {
    AgentRuntime runtime({}, models(), {.max_steps = 1});
    std::string next;
    const auto result = runtime.ask("initial", {
        .text_delta = [&](auto) { next = "use a smaller example"; },
        .take_guidance = [&] { return std::exchange(next, {}); }});
    check(result.status == TurnStatus::Failed && result.task_paused, "Outdated draft was accepted");
    const auto& session = runtime.state().session;
    check(session.history().empty() && session.paused());
    const auto prompt = session.paused()->question;
    check(prompt == "initial\n\n[User guidance]\nuse a smaller example");
    check(runtime.run_usage().budget.requests == 1);
    check(runtime.ask(prompt, {.mode = TaskMode::Continue}).answered());
    check(!session.paused() && session.history().size() == 2 && session.history().front().content == prompt);
    check(runtime.run_usage().budget.requests == 2);
}

void rewind_turns() {
    auto storage = std::make_unique<MemoryStore>();
    auto& store = *storage;
    AgentRuntime runtime({}, models(), {}, std::move(storage));
    runtime.open("rewindable", true);
    check(runtime.ask("one").answered() && runtime.ask("two").answered() && runtime.ask("three").answered(),
          "Rewind fixture failed");
    const auto rev_before = store.saved.revision;
    store.fail_save = true;
    mint::test::expect_error([&] { static_cast<void>(runtime.rewind(1)); });
    check(runtime.state().session.history().size() == 6 && runtime.state().revision == rev_before,
          "Failed rewind mutated in-memory history");
    store.fail_save = false;
    check(runtime.rewind(2) == 1 && !runtime.last_usage(), "Rewind did not update state or clear last_usage");
    check(store.saved.revision == rev_before + 1 && store.saved.session.history().size() == 2 &&
          store.saved.session.history()[0].content == "one", "Rewind did not persist");
}

void tool_started_access() {
    struct ScriptedProvider final : Provider {
        ScriptedProvider() : Provider({"test", "local", {}, {}, {}}) {}
        std::string_view protocol() const override { return "local"; }
        void preflight() const override {}
        ContextReport take_context() override { return {}; }
        ModelReply infer(const Turn& turn, TurnBudget& budget, std::size_t) override {
            budget.reserve(100);
            budget.settle({100, 0, 10}, true);
            if (turn.steps.empty()) {
                return {"", {{"r", "inspect", {}}, {"w", "modify", {}}, {"x", "run_cmd", {}}, {"u", "ghost", {}}}, {}};
            }
            return {"done", {}, {}};
        }
    };
    ToolRegistry tools;
    tools.add({"inspect", "Read", {}}, [](const auto&) { return "ok"; });
    tools.add_write({"modify", "Write", {}}, [](const auto&, const auto&) { return "ok"; });
    tools.add_command({"run_cmd", "Exec", {}}, [](const auto&, const auto&) { return "ok"; });
    AgentRuntime runtime(std::move(tools),
                         ModelRouter(std::make_unique<ScriptedProvider>(), nullptr, {}, 8192));
    std::vector<std::pair<std::string, ToolAccess>> seen;
    const auto sub = runtime.subscribe([&](const RuntimeEvent& event) {
        if (const auto* started = std::get_if<ToolStarted>(&event.data))
            seen.emplace_back(started->name, started->access);
    });
    check(runtime.ask("run tools").answered(), "Tool access turn failed");
    check(seen.size() == 4, "Expected four ToolStarted events");
    check(seen[0] == std::pair<std::string, ToolAccess>{"inspect", ToolAccess::ReadOnly});
    check(seen[1] == std::pair<std::string, ToolAccess>{"modify", ToolAccess::Write});
    check(seen[2] == std::pair<std::string, ToolAccess>{"run_cmd", ToolAccess::Execute});
    check(seen[3] == std::pair<std::string, ToolAccess>{"unknown", ToolAccess::ReadOnly});
}

void switch_provider_keeps_chat() {
    auto storage = std::make_unique<MemoryStore>();
    AgentRuntime runtime({}, models(), {}, std::move(storage));
    runtime.open("work", true);
    check(runtime.ask("first question").answered(), "Initial turn failed");
    check(runtime.state().name == "work" && runtime.state().session.history().size() == 2);

    auto second_storage = std::make_unique<MemoryStore>();
    runtime.switch_provider_preserving_chat(
        ModelRouter(std::make_unique<LocalProvider>("other-model", "other-protocol", "https://other.invalid"),
                    nullptr, {}, 8192),
        std::move(second_storage));
    // History survives while the runtime detaches from the old endpoint's named session.
    // 对话历史得以保留，同时运行时与旧端点的命名会话解绑。
    check(runtime.state().name.empty() && runtime.state().revision == 0, "Expected detached anonymous session");
    check(runtime.state().session.history().size() == 2 &&
          runtime.state().session.history().front().content == "first question",
          "History lost on switch_provider_preserving_chat");
    check(runtime.models().primary().model == "other-model", "New model not active");
    check(runtime.ask("second question").answered(), "Follow-up turn on new provider failed");
    check(runtime.state().session.history().size() == 4, "Expected combined history across providers");
}
} // namespace（匿名命名空间）

int main() {
    finish_failure();
    summary_failure_before_reservation();
    profile_summary_limit();
    anonymous_turns();
    run_budget();
    switch_models();
    summary_changes();
    semantic_charges();
    stale_summary();
    manual_compaction();
    named_turns();
    rewind_turns();
    recover_guided_turn();
    tool_started_access();
    switch_provider_keeps_chat();
}
