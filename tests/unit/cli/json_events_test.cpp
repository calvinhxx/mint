#include "cli/json_events.h"
#include "support/check.h"

#include <chrono>
#include <string>
#include <string_view>

namespace {
using namespace mint;
using namespace std::chrono_literals;

using mint::test::check;

void contains(std::string_view json, std::string_view needle) {
    check(json.find(needle) != json.npos, std::string(needle) + " not in " + std::string(json));
}

RuntimeEvent make_event(EventData data) {
    return RuntimeEvent{.turn_id = 7, .sequence = 3, .subagent_id = 1, .data = std::move(data), .elapsed = 1250us};
}

} // namespace（匿名命名空间）

int main() {
    BudgetSnapshot snap;
    snap.requests = 2;
    snap.unconfirmed = 1;
    snap.input = 500;
    snap.cached = 200;
    snap.output = 80;
    snap.nano_usd = 123456;
    snap.cache_complete = false;
    snap.overrun = true;
    snap.reserved = {100, 20, 456};

    const ExternalUsage ext{.scheduled = 2, .completed = 1, .requests = 3, .calls = 4};

    // Cover every RuntimeEvent variant and verify header metadata.
    // 覆盖全部 RuntimeEvent 变体并校验公共头部字段。
    const auto s1 = format_json_event(make_event(TurnStarted{8, 16}));
    contains(s1, R"("schema_version":1,"type":"turn_started","turn_id":7,"sequence":3,"subagent_id":1,"elapsed_us":1250)");
    contains(s1, R"("max_steps":8,"max_calls":16)");

    contains(format_json_event(make_event(InferenceStarted{2, true})),
             R"("type":"inference_started","turn_id":7,"sequence":3,"subagent_id":1,"elapsed_us":1250,"step":2,"answer_only":true)");
    const auto retry = format_json_event(make_event(InferenceRetry{2, 3, 503, 125}), "abc");
    contains(retry, R"("request_id":"abc","type":"inference_retry")");
    contains(retry, R"("step":2,"next_attempt":3,"http_status":503,"delay_ms":125)");
    contains(format_json_event(make_event(InferenceFinished{2, ExecutionStatus::Succeeded, 3, 4500us})),
             R"("type":"inference_finished","turn_id":7,"sequence":3,"subagent_id":1,"elapsed_us":1250,"step":2,"status":"succeeded","tool_calls":3,"duration_us":4500)");
    contains(format_json_event(make_event(ParallelReadsStarted{1, 4})),
             R"("type":"parallel_reads_started","turn_id":7,"sequence":3,"subagent_id":1,"elapsed_us":1250,"step":1,"workers":4)");
    contains(format_json_event(make_event(ToolStarted{1, 0, "read_file"})),
             R"("type":"tool_started","turn_id":7,"sequence":3,"subagent_id":1,"elapsed_us":1250,"step":1,"index":0,"name":"read_file")");

    const auto tool_done_no_dur = format_json_event(make_event(ToolFinished{1, 0, ExecutionStatus::Cancelled, true, std::nullopt}));
    contains(tool_done_no_dur, R"("status":"cancelled","reused":true,"duration_us":null)");
    const auto tool_done_dur = format_json_event(make_event(ToolFinished{1, 0, ExecutionStatus::Failed, false, 99us}));
    contains(tool_done_dur, R"("status":"failed","reused":false,"duration_us":99)");

    contains(format_json_event(make_event(PlanUpdated{3, 1, 1, 2})),
             R"("type":"plan_updated","turn_id":7,"sequence":3,"subagent_id":1,"elapsed_us":1250,"steps":3,"completed":1,"blocked":1,"active_step":2)");
    contains(format_json_event(make_event(ParallelSubagentsStarted{})),
             R"("type":"parallel_subagents_started")");
    contains(format_json_event(make_event(SubagentStarted{true})),
             R"("type":"subagent_started","turn_id":7,"sequence":3,"subagent_id":1,"elapsed_us":1250,"external":true)");
    contains(format_json_event(make_event(SubagentFinished{2, 5, false})),
             R"("type":"subagent_finished","turn_id":7,"sequence":3,"subagent_id":1,"elapsed_us":1250,"requests":2,"calls":5,"external":false)");

    const auto budget_ev = format_json_event(make_event(BudgetUpdated{snap}));
    contains(budget_ev, R"("cached":null)");
    contains(budget_ev, R"("overrun":true)");
    contains(budget_ev, R"("reserved":{"input":100,"output":20,"nano_usd":456})");

    const auto finished = format_json_event(make_event(TurnFinished{TurnStatus::SaveFailed, snap, ext}));
    contains(finished, R"("type":"turn_finished")");
    contains(finished, R"("status":"save_failed")");
    contains(finished, R"("external":{"scheduled":2,"completed":1,"requests":3,"calls":4})");

    snap.cache_complete = true;
    const auto summary = format_json_event(make_event(SemanticSummaryFinished{ExecutionStatus::Succeeded, snap, 777us}));
    contains(summary, R"("type":"semantic_summary_finished")");
    contains(summary, R"("cached":200)");
    contains(summary, R"("duration_us":777)");

    // Verify RFC 8259 string escaping including control bytes, DEL, quotes, backslashes, and UTF-8.
    // 校验 RFC 8259 字符串转义，涵盖控制字符、DEL、引号、反斜杠及 UTF-8。
    std::string tricky = "a\"b\\c\b\f\n\r\t";
    tricky.push_back('\x01');
    tricky.push_back('\x1f');
    tricky.push_back('\x7f');
    tricky += "你好🌱";
    const auto err_json = format_json_error(tricky);
    contains(err_json, R"("schema_version":1,"type":"error","error":"a\"b\\c\b\f\n\r\t\u0001\u001f\u007f你好🌱")");

    TurnResult result;
    result.status = TurnStatus::Completed;
    result.answer = "line1\nline2";
    result.external = ext;
    result.connection_failed = false;

    RunUsage run;
    run.budget = snap;
    run.limit_nano_usd = 500000;
    const auto result_json = format_json_result(result, std::nullopt, run, "gpt-test");
    contains(result_json, R"("type":"result","status":"completed","answered":true,"answer":"line1\nline2")");
    contains(result_json, R"("model":"gpt-test","connection_failed":false)");
    contains(result_json, R"("limit_nano_usd":500000,"remaining_nano_usd":376544)");
    contains(result_json, R"("external":{"scheduled":2,"completed":1,"requests":3,"calls":4})");
    check(result_json.find('\n') == result_json.npos, "JSONL result must be single-line");

    const auto delta_json = format_json_delta("hi\n🌱");
    contains(delta_json, R"({"schema_version":1,"type":"text_delta","text":"hi\n🌱"})");
    const auto thinking_json = format_json_thinking_delta("plan\nstep");
    contains(thinking_json, R"({"schema_version":1,"type":"thinking_delta","text":"plan\nstep"})");

    const auto hook = format_hook_payload("pre_tool", "a\"b", "c\\d", "x\ny\t🌱");
    check(hook == R"({"event":"pre_tool","model":"a\"b","session":"c\\d","detail":"x\ny\t🌱"})",
          "Hook payload must use the same escaping without a JSONL envelope");

    const auto nested = ToolBox<ToolArray>(ToolArray{{std::int64_t{-5}, true, nullptr, std::string("天气\n")}});
    const ToolArguments args{{"items", nested}, {"options", ToolBox<ToolObject>(ToolObject{{{"ok", false}}})}};
    const auto encoded = format_tool_arguments_json(args);
    check(encoded == R"({"items":[-5,true,null,"天气\n"],"options":{"ok":false}})");
    check(format_tool_arguments_json(args, encoded.size()) == encoded);
    check(format_tool_arguments_json(args, encoded.size() - 1) ==
          R"({"truncated":true,"bytes":)" + std::to_string(encoded.size()) + "}");
    contains(format_hook_payload("post_tool", "test", {}, "inspect", encoded), "\"arguments\":" + encoded);
    const auto live = format_json_status("test", {}, 0, "low", false, "s", ServerActivity{false, {}, 0, false});
    contains(live, R"("busy":false,"active_request_id":null,"queued":0,"cancelling":false)");
    check(live.find("pending_approval_id") == live.npos, "Empty pending_approval_id should be omitted");
    const auto waiting = format_json_status("test", {}, 0, "low", false, "s",
                                            ServerActivity{true, "req-1", 0, false, "appr-1"});
    contains(waiting, R"("pending_approval_id":"appr-1")");
    const auto appr = format_json_approval_request("appr-1", "edit", "--- diff", "req-1", "src/a.cpp");
    contains(appr, R"("request_id":"req-1","type":"approval_request","approval_id":"appr-1","kind":"edit","target":"src/a.cpp","preview":"--- diff")");
    const auto appr_no_target = format_json_approval_request("appr-2", "command", "echo hi", "req-2");
    contains(appr_no_target, R"("approval_id":"appr-2","kind":"command","preview":"echo hi")");
    check(appr_no_target.find("\"target\"") == appr_no_target.npos, "Empty target should be omitted");
    const auto del = format_json_delta("\x7f⚡\x7f");
    contains(del, R"("text":"\u007f⚡\u007f")");
    contains(format_json_error("x\xff"), "x\xef\xbf\xbd");
}
