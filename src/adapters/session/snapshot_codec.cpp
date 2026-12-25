#include "snapshot_codec.h"
#include "core/text.h"
#include "journal_index.h"
#include "turn_journal.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint::snapshot_codec {
namespace {

using Json = nlohmann::json;
constexpr unsigned snapshot_version = 1;

// Persist only the plan text, status and aggregate counts. Validate before restoring any state.
// 仅保存计划文字、状态和累计次数。恢复状态前先完成校验。
TaskPlan load_plan(const Json& data) try {
    if (!data.is_object() || data.size() != 2) invalid();
    const auto& items = data.at("steps");
    if (!items.is_array() || items.empty() || items.size() > max_plan_steps) invalid();
    std::vector<PlanStep> steps;
    for (const auto& item : items) {
        if (!item.is_object()) invalid();
        const bool has_owner = item.contains("owner");
        if (item.size() != (has_owner ? 6u : 5u) || !item.at("ok").is_number_unsigned() ||
            !item.at("failed").is_number_unsigned() || !item.at("reused").is_number_unsigned())
            invalid();
        if (has_owner && !item.at("owner").is_string()) invalid();
        steps.push_back({item.at("step").get<std::string>(), item.at("status").get<std::string>(),
                         item.at("ok").get<std::uint64_t>(), item.at("failed").get<std::uint64_t>(),
                         item.at("reused").get<std::uint64_t>(),
                         has_owner ? item.at("owner").get<std::string>() : std::string{}});
    }
    return TaskPlan::restore(std::move(steps), data.at("explanation").get<std::string>());
} catch (const std::invalid_argument&) {
    invalid();
}

Json save_plan(const TaskPlan& plan) {
    auto steps = Json::array();
    for (const auto& step : plan.steps()) {
        Json entry{{"step", step.step}, {"status", step.status}, {"ok", step.ok},
                   {"failed", step.failed}, {"reused", step.reused}};
        if (!step.owner.empty()) entry["owner"] = step.owner;
        steps.push_back(std::move(entry));
    }
    return {{"steps", std::move(steps)}, {"explanation", plan.explanation()}};
}

std::size_t load_count(const Json& value) {
    if (!value.is_number_unsigned() || value.get<std::uint64_t>() > 1'000'000'000) invalid();
    return value.get<std::size_t>();
}

void validate_task(const PausedTask& task) {
    if (task.question.size() > PausedTask::max_question ||
        task.question.find_first_not_of(" \n\r\t") == std::string::npos ||
        task.succeeded > 1'000'000'000 || task.failed > 1'000'000'000 ||
        task.actions.size() > PausedTask::max_actions ||
        (task.plan_only && (!task.actions.empty() || task.verification || task.proposal)) ||
        ((!task.durable || task.plan_only) && !task.workers.empty()) ||
        !valid_worker_progress(task.workers)) invalid();
}

PausedTask load_task(const Json& data) {
    const bool durable = data.contains("durable");
    if (!data.is_object() || data.size() != (durable ? 10u : 8u) || !data.at("plan_only").is_boolean()) invalid();
    PausedTask task;
    task.question = data.at("question").get<std::string>();
    task.plan_only = data.at("plan_only").get<bool>();
    task.succeeded = load_count(data.at("succeeded"));
    task.failed = load_count(data.at("failed"));
    const auto& actions = data.at("actions");
    if (!actions.is_array() || actions.size() > PausedTask::max_actions) invalid();
    for (const auto& action : actions) {
        if (!action.is_number_unsigned()) invalid();
        task.actions.push_back(action.get<std::uint64_t>());
    }
    if (!data.at("verification").is_null()) {
        if (!data.at("verification").is_number_unsigned()) invalid();
        task.verification = data.at("verification").get<std::uint64_t>();
    }
    if (!data.at("proposal").is_null()) {
        if (!data.at("proposal").is_number_unsigned()) invalid();
        task.proposal = data.at("proposal").get<std::uint64_t>();
    }
    if (!data.at("plan").is_null()) task.plan = load_plan(data.at("plan"));
    if (durable) {
        const auto& workers = data.at("workers");
        if (!data.at("durable").is_boolean() || !data.at("durable").get<bool>() ||
            !workers.is_array() || workers.size() > PausedTask::max_workers) invalid();
        task.durable = true;
        for (const auto& item : workers) {
            const bool identified = item.contains("profile_key");
            if (!item.is_object() || item.size() != (identified ? 10u : 8u) ||
                (identified && !item.at("profile_key").is_number_unsigned())) invalid();
            const auto& dependencies = item.at("depends_on");
            if (!dependencies.is_array() || dependencies.size() >= PausedTask::max_workers) invalid();
            task.workers.push_back({
                item.at("id").get<std::string>(), item.at("task").get<std::string>(),
                item.at("status").get<std::string>(), item.at("report").get<std::string>(),
                dependencies.get<std::vector<std::string>>(), load_count(item.at("attempts")),
                load_count(item.at("requests")), load_count(item.at("calls")),
                identified ? item.at("agent").get<std::string>() : std::string{},
                identified ? std::optional{item.at("profile_key").get<std::uint64_t>()} : std::nullopt
            });
        }
    }
    validate_task(task);
    return task;
}

Json save_task(const PausedTask& task) {
    validate_task(task);
    Json data{{"question", task.question}, {"plan_only", task.plan_only}, {"succeeded", task.succeeded},
              {"failed", task.failed}, {"actions", task.actions},
              {"proposal", task.proposal ? Json(*task.proposal) : Json(nullptr)},
              {"verification", task.verification ? Json(*task.verification) : Json(nullptr)},
              {"plan", task.plan.empty() ? Json(nullptr) : save_plan(task.plan)}};
    // Keep legacy pause records byte-compatible, including their exact set of fields.
    // 旧版暂停记录保留完全相同的字段和字节布局。
    if (task.durable) {
        auto workers = Json::array();
        for (const auto& worker : task.workers) {
            workers.push_back({{"id", worker.id}, {"task", worker.task}, {"status", worker.status},
                               {"report", worker.report}, {"depends_on", worker.depends_on},
                               {"attempts", worker.attempts}, {"requests", worker.requests}, {"calls", worker.calls}});
            if (worker.profile_key) {
                workers.back()["agent"] = worker.agent;
                workers.back()["profile_key"] = *worker.profile_key;
            }
        }
        data["durable"] = true;
        data["workers"] = std::move(workers);
    }
    return data;
}

// Keep local excerpts and an optional generated note as historical data with fixed provenance.
// 本地摘录和可选的模型摘要均按来源明确的历史数据保存。
ConversationSummary load_summary(const Json& data) try {
    const bool generated = data.contains("semantic");
    if (!data.is_object() || data.size() != (generated ? 3u : 2u) ||
        !data.at("exchanges").is_number_unsigned()) invalid();
    const auto exchanges = data.at("exchanges").get<std::uint64_t>();
    const auto& items = data.at("entries");
    if (!exchanges || !items.is_array() || items.size() > ConversationSummary::max_entries)
        invalid();
    std::vector<SummaryEntry> entries;
    entries.reserve(items.size());
    auto remaining = ConversationSummary::max_bytes;
    for (const auto& item : items) {
        if (!item.is_object() || item.size() != 3 || !item.at("exchange").is_number_unsigned() ||
            !item.at("user").is_boolean() || !item.at("text").is_string())
            invalid();
        const auto& text = item.at("text").get_ref<const std::string&>();
        if (text.size() > remaining) invalid();
        remaining -= text.size();
        entries.push_back({item.at("exchange").get<std::uint64_t>(), item.at("user").get<bool>(), text});
    }
    if (!generated) return ConversationSummary::restore(exchanges, std::move(entries));
    const auto& note = data.at("semantic");
    if (!note.is_object() || note.size() != 2 || !note.at("through").is_number_unsigned() ||
        !note.at("text").is_string()) invalid();
    const auto& text = note.at("text").get_ref<const std::string&>();
    if (text.empty() || text.size() > ConversationSummary::max_semantic_bytes) invalid();
    return ConversationSummary::restore(exchanges, std::move(entries), text, note.at("through").get<std::uint64_t>());
} catch (const std::invalid_argument&) {
    invalid();
}

Json save_summary(const ConversationSummary& summary) {
    auto entries = Json::array();
    for (const auto& entry : summary.entries())
        entries.push_back({{"exchange", entry.exchange}, {"user", entry.user}, {"text", entry.text}});
    Json data{{"exchanges", summary.exchanges()}, {"entries", std::move(entries)}};
    if (!summary.semantic().empty())
        data["semantic"] = {{"text", summary.semantic()}, {"through", summary.semantic_through()}};
    return data;
}

std::vector<ToolTrace> load_traces(const Json& data) {
    if (!data.is_array() || data.size() > Session::max_traces_per_exchange) invalid();
    std::vector<ToolTrace> traces;
    traces.reserve(data.size());
    const auto valid_str = [](const Json& value, std::size_t limit, bool non_empty) {
        if (!value.is_string()) return false;
        const auto& text = value.get_ref<const std::string&>();
        if ((non_empty && text.empty()) || text.size() > limit) return false;
        return is_text(text) && !unsafe_display(text);
    };
    for (const auto& item : data) {
        if (!item.is_object() || item.size() != 4 || !item.at("failed").is_boolean()) invalid();
        if (!valid_str(item.at("name"), 64, true) ||
            !valid_str(item.at("target"), 96, false) ||
            !valid_str(item.at("summary"), Session::max_trace_summary_bytes, false))
            invalid();
        traces.push_back({
            .name = item.at("name").get<std::string>(),
            .target = item.at("target").get<std::string>(),
            .failed = item.at("failed").get<bool>(),
            .summary = item.at("summary").get<std::string>(),
        });
    }
    return traces;
}

Json save_traces(std::span<const ToolTrace> traces) {
    auto list = Json::array();
    for (const auto& trace : traces) {
        list.push_back({{"name", trace.name},
                        {"target", trace.target},
                        {"failed", trace.failed},
                        {"summary", trace.summary}});
    }
    return list;
}

} // namespace（匿名命名空间）

[[noreturn]] void invalid() {
    throw std::runtime_error("Invalid or incompatible saved session.");
}

void validate_name(const std::string& name) try {
    if (name.empty() || name.size() > 64 || name == "." || name == ".." ||
        name.front() == '-' || name.front() == ' ' || name.back() == ' ' ||
        name.find_first_of("/\\") != name.npos ||
        std::ranges::any_of(name, [](unsigned char c) { return c < 32 || c == 127; }))
        throw std::runtime_error("Invalid session name. Use 1-64 UTF-8 bytes without path separators.");
    // Validate UTF-8 before sending a potentially billable request.
    // 在发送可能计费的请求前，先检查名称是否为合法的 UTF-8。
    static_cast<void>(Json(name).dump());
} catch (const Json::exception&) {
    throw std::runtime_error("Invalid UTF-8 in session name.");
}

ConversationState decode(std::string_view bytes, std::string_view workspace,
                         std::optional<std::string_view> expected_endpoint) try {
    if (bytes.size() > max_bytes) invalid();
    // The parser overwrites duplicate keys. A recovery record must have one unambiguous value per key.
    // 解析器会覆盖重复键，恢复记录的每个键只能有一个明确值。
    std::array<std::size_t, 6> keys{};
    const auto data = Json::parse(bytes,
        [&](std::size_t depth, Json::parse_event_t event, Json& value) {
            if (depth >= keys.size()) invalid();
            if (event == Json::parse_event_t::object_start) keys[depth] = 0;
            if (event == Json::parse_event_t::key) ++keys[depth - 1];
            if (event == Json::parse_event_t::object_end && keys[depth] != value.size()) invalid();
            return true;
        });
    if (!data.at("version").is_number_unsigned() || data.at("version") != snapshot_version ||
        data.at("workspace").get_ref<const std::string&>() != workspace || !data.at("revision").is_number_unsigned())
        invalid();
    if (expected_endpoint && data.at("endpoint_id").get_ref<const std::string&>() != *expected_endpoint)
        throw std::runtime_error("This session belongs to a different API endpoint.");

    ConversationState state;
    state.name = data.at("name").get<std::string>();
    if (data.contains("title")) {
        state.title = data.at("title").get<std::string>();
        if (!ConversationState::valid_title(state.title)) invalid();
    }
    state.revision = data.at("revision").get<std::uint64_t>();
    if (data.contains("forked_from")) {
        if (!data.at("forked_from").is_string()) invalid();
        state.forked_from = data.at("forked_from").get<std::string>();
        if (state.forked_from.empty() || state.forked_from.size() > 128 ||
            state.forked_from.find_first_of("\r\n") != state.forked_from.npos ||
            !std::ranges::all_of(state.forked_from, [](unsigned char c) { return c >= 32 && c != 127; }))
            invalid();
    }
    auto metadata = std::make_shared<StoredFiles>();
    metadata->inspection_only = !expected_endpoint.has_value();
    metadata->endpoint_id = data.at("endpoint_id").get<std::string>();
    if (data.contains("checkpoint_id")) {
        metadata->checkpoint_id = data.at("checkpoint_id").get<std::string>();
        if (!turn_journal::valid_id(metadata->checkpoint_id)) invalid();
    }
    if (data.contains("journal")) metadata->journal = journal_index::load_journal(data.at("journal"));
    if (data.contains("undo")) {
        if (!metadata->journal.empty()) invalid();
        state.undo = journal_index::load_undo(data.at("undo"), metadata->checkpoint_id);
    }
    state.metadata = std::move(metadata);
    const auto& turns = data.at("exchanges");
    if (!state.revision || !turns.is_array() ||
        (turns.empty() && !state.has_checkpoints() && !state.has_interrupted_edits() &&
         !data.contains("paused_task") && !data.value("cleared_task", false)) || turns.size() > Session::max_exchanges)
        invalid();
    // Reconstruct fixed user/assistant pairs. A file cannot inject roles, tools or instructions.
    // 只重建固定的用户与助手问答对，文件不能指定角色、工具或系统指令。
    // Older snapshots only record the latest plan. Bind it to the newest retained exchange.
    // 旧版快照仅记录当前计划，将其绑定到最新保留的问答。
    const auto revisions = data.find("prior_plans");
    const bool has_current = data.contains("plan") || data.contains("plan_turn");
    if (revisions != data.end() && (!has_current || !revisions->is_object() ||
        revisions->size() >= Session::max_plan_revisions)) invalid();
    std::size_t current = turns.size();
    if (data.contains("plan_turn")) {
        if (!data.at("plan_turn").is_number_unsigned() || data.at("plan_turn") > turns.size()) invalid();
        current = data.at("plan_turn").get<std::size_t>();
    }
    std::size_t restored = 0;
    const auto restore_plan = [&](std::size_t index) {
        if (index == current && has_current) {
            state.session.set_plan(data.contains("plan") ? load_plan(data.at("plan")) : TaskPlan{});
        } else if (index < current && revisions != data.end()) {
            const auto found = revisions->find(std::to_string(index));
            if (found == revisions->end()) return;
            state.session.set_plan(found->is_null() ? TaskPlan{} : load_plan(*found));
            ++restored;
        }
    };
    const auto top_traces = data.find("tool_traces");
    if (top_traces != data.end() && (!top_traces->is_array() || top_traces->size() != turns.size()))
        invalid();
    restore_plan(0);
    for (std::size_t idx = 0; idx < turns.size(); ++idx) {
        const auto& turn = turns[idx];
        auto question = turn.at("question").get<std::string>();
        auto answer = turn.at("answer").get<std::string>();
        if (question.find_first_not_of(" \t\r\n") == question.npos ||
            answer.find_first_not_of(" \t\r\n") == answer.npos) invalid();
        std::vector<ToolTrace> traces;
        if (top_traces != data.end()) {
            if (turn.contains("tool_traces")) invalid();
            traces = load_traces((*top_traces)[idx]);
        } else if (turn.contains("tool_traces")) {
            traces = load_traces(turn.at("tool_traces"));
        }
        state.session.remember(std::move(question), std::move(answer), std::move(traces));
        if (state.has_checkpoints() && turn.contains("checkpoint")) {
            const auto& linked = turn.at("checkpoint");
            if (!linked.is_number_unsigned() || !linked.get<std::uint64_t>() ||
                linked.get<std::uint64_t>() > std::numeric_limits<std::size_t>::max()) invalid();
            state.session.link_checkpoint(linked.get<std::size_t>());
        }
        restore_plan(state.session.history().size() / 2);
    }
    if (revisions != data.end() && restored != revisions->size()) invalid();
    if (data.value("awaiting_approval", false)) {
        if (turns.empty()) invalid();
        state.session.await_approval(true);
    }
    if (data.contains("paused_task")) state.session.pause(load_task(data.at("paused_task")));
    if (data.contains("summary")) state.session.set_summary(load_summary(data.at("summary")));
    if (data.contains("archived_exchanges")) {
        const auto& count = data.at("archived_exchanges");
        if (data.contains("summary") || !count.is_number_unsigned() || !count.get<std::uint64_t>()) invalid();
        state.session.set_summary(ConversationSummary::count_only(count.get<std::uint64_t>()));
    }
    return state;
} catch (const Json::exception&) {
    invalid();
}

std::string encode(const ConversationState& state, const std::string& name, std::uint64_t revision,
                   const std::string& workspace, const std::string& endpoint, const std::string& id,
                   const JournalIndex& journal, const UndoProgress* undo) try {
    const auto& messages = state.session.history();
    const bool empty = messages.empty() && id.empty() && journal.empty() && !state.session.paused();
    if (empty && !revision) throw std::runtime_error("No completed exchanges to save.");
    if (revision == std::numeric_limits<std::uint64_t>::max()) invalid();
    auto turns = Json::array();
    auto trace_rows = Json::array();
    bool any_traces = false;
    for (std::size_t i = 0; i < messages.size(); i += 2) {
        turns.push_back({{"question", messages[i].content}, {"answer", messages.at(i + 1).content}});
        const auto traces = state.session.tool_traces(i / 2);
        if (!traces.empty()) any_traces = true;
        trace_rows.push_back(save_traces(traces));
        if (!id.empty() && state.session.checkpoint(i / 2))
            turns.back()["checkpoint"] = state.session.checkpoint(i / 2);
    }
    Json data{{"version", snapshot_version}, {"workspace", workspace}, {"name", name},
              {"endpoint_id", endpoint}, {"revision", revision + 1},
              {"exchanges", std::move(turns)}};
    // Store tool traces as an optional top-level array so exchanges entries stay strictly {question, answer}.
    // 将工具轨迹存为可选顶层数组，保持 exchanges 条目严格为 {question, answer}。
    if (any_traces) data["tool_traces"] = std::move(trace_rows);
    if (!ConversationState::valid_title(state.title))
        throw std::runtime_error("Use a single-line UTF-8 title of up to 160 bytes.");
    if (!state.title.empty()) data["title"] = state.title;
    if (!id.empty()) data["checkpoint_id"] = id;
    if (!state.forked_from.empty()) data["forked_from"] = state.forked_from;
    if (!journal.empty()) data["journal"] = journal_index::save_journal(journal);
    if (undo) data["undo"] = journal_index::save_undo(*undo, id);
    if (const auto plans = state.session.plans(); !plans.empty()) {
        if (!plans.back().value.empty()) data["plan"] = save_plan(plans.back().value);
        if (plans.size() > 1 || plans.back().exchange != messages.size() / 2)
            data["plan_turn"] = plans.back().exchange;
        for (const auto& record : plans.first(plans.size() - 1))
            data["prior_plans"][std::to_string(record.exchange)] =
                record.value.empty() ? Json(nullptr) : save_plan(record.value);
    }
    const auto& paused = state.session.paused();
    // Suppress approval only for the claimed proposal. A later, unrelated proposal still needs review.
    // 仅省略已开始执行的提案审批，之后的新提案仍需审核。
    if (state.session.awaiting_approval()) {
        if (messages.empty()) invalid();
        if (!paused || !paused->durable || !paused->proposal ||
            *paused->proposal != state.session.proposal_key(messages.size() / 2 - 1))
            data["awaiting_approval"] = true;
    }
    if (paused) data["paused_task"] = save_task(*paused);
    if (empty) data["cleared_task"] = true;
    if (!state.session.summary().empty()) data["summary"] = save_summary(state.session.summary());
    else if (state.session.summary().exchanges()) data["archived_exchanges"] = state.session.summary().exchanges();
    auto bytes = data.dump();
    if (bytes.size() > max_bytes && data.erase("prior_plans")) bytes = data.dump();
    if (bytes.size() > max_bytes && data.erase("tool_traces")) bytes = data.dump();
    if (bytes.size() > max_bytes) {
        for (auto& exchange : data["exchanges"]) exchange.erase("checkpoint");
        bytes = data.dump();
    }
    if (bytes.size() > max_bytes) throw std::runtime_error("Session exceeds 4 MiB.");

    return bytes;
} catch (const Json::exception&) {
    invalid();
}

} // namespace mint::snapshot_codec（命名空间结束）
