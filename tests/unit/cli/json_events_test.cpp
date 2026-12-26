#include "cli/json_events.h"
#include "protocol/request.h"
#include "support/check.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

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

    result.status = TurnStatus::Failed;
    result.publication_uncertain = result.save_failed = result.requires_resume = true;
    result.file_report = "private filename";
    result.session = "review";
    result.checkpoint_id = 7;
    const auto failed = format_json_result(result, std::nullopt, run, "gpt-test");
    contains(failed, R"("publication_uncertain":true)");
    contains(failed, R"("save_failed":true)");
    contains(failed, R"("requires_resume":true)");
    contains(failed, R"("session":"review")");
    contains(failed, R"("checkpoint_id":7)");
    check(failed.find("saved_revision") == failed.npos && failed.find("private filename") == failed.npos);
    // The envelope must preserve every field of a failed runtime result, including recovery flags.
    // 封装后的失败结果必须保留运行时的所有字段，包括恢复标记。
    result.error = "recovery required";
    result.task_paused = true;
    const auto payload = format_json_result(result, std::nullopt, run, "gpt-test", "7");
    check(format_json_result(result, std::nullopt, run, "gpt-test", "7", true) ==
          format_jsonrpc_result("7", payload));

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

    // Verify structured hook output parsing including timeout, signal, JSON decisions, and legacy fallback.
    // 校验结构化钩子输出解析，涵盖超时、信号、JSON 决策及旧版纯文本回退。
    const auto hook_timeout = parse_hook_output("ignored", 0, true, 0);
    check(hook_timeout.block && hook_timeout.reason == "hook timed out." && hook_timeout.system_message.empty());
    const auto hook_signal = parse_hook_output("ignored", 0, false, 9);
    check(hook_signal.block && hook_signal.reason == "hook terminated by signal 9." && hook_signal.system_message.empty());
    const auto hook_block_default = parse_hook_output(R"(  {"decision":"block"}  )", 0, false, 0);
    check(hook_block_default.block && hook_block_default.reason == "blocked by hook" &&
          hook_block_default.system_message.empty());
    const auto hook_block_rich = parse_hook_output(
        "{\"decision\":\"block\",\"reason\":\"bad\\narg\\t!\",\"system_message\":\"line1\\nline2\\t\\u0001\\u007f\"}",
        0, false, 0);
    check(hook_block_rich.block && hook_block_rich.reason == "bad arg !" &&
          hook_block_rich.system_message == "line1\nline2\t??");
    const auto hook_allow = parse_hook_output(
        R"({"decision":"allow","reason":"ignored","system_message":"ok note"})", 1, false, 0);
    check(!hook_allow.block && hook_allow.reason.empty() && hook_allow.system_message == "ok note");
    const auto hook_msg_only_ok = parse_hook_output(R"({"system_message":"info"})", 0, false, 0);
    check(!hook_msg_only_ok.block && hook_msg_only_ok.reason.empty() && hook_msg_only_ok.system_message == "info");
    const auto hook_msg_only_fail = parse_hook_output(R"({"system_message":"info"})", 3, false, 0);
    check(hook_msg_only_fail.block && hook_msg_only_fail.reason == "hook exited with code 3" &&
          hook_msg_only_fail.system_message == "info");
    const auto hook_reason_fail = parse_hook_output(R"({"reason":"denied"})", 2, false, 0);
    check(hook_reason_fail.block && hook_reason_fail.reason == "denied");
    const auto hook_invalid_json = parse_hook_output("{broken", 1, false, 0);
    check(hook_invalid_json.block && hook_invalid_json.reason == "{broken" && hook_invalid_json.system_message.empty());
    const auto hook_legacy_ok = parse_hook_output("warn\nline2\r\n", 0, false, 0);
    check(!hook_legacy_ok.block && hook_legacy_ok.reason == "warn line2" && hook_legacy_ok.system_message.empty());
    const auto hook_legacy_fail_empty = parse_hook_output("   ", 2, false, 0);
    check(hook_legacy_fail_empty.block && hook_legacy_fail_empty.reason == "hook exited with code 2");
    const auto hook_legacy_fail = parse_hook_output("plain error", 2, false, 0);
    check(hook_legacy_fail.block && hook_legacy_fail.reason == "plain error");
    std::string long_reason(180 * 3, '\0');
    for (std::size_t i = 0; i < 180; ++i) long_reason.replace(i * 3, 3, "你");
    const auto hook_truncated = parse_hook_output(
        std::string(R"({"decision":"block","reason":")") + long_reason + R"(","system_message":")" +
            long_reason + long_reason + R"("})",
        0, false, 0);
    check(hook_truncated.block && hook_truncated.reason.size() == 510 &&
          hook_truncated.system_message.size() == 1023);
    const std::string oversized_json = "{\"decision\":\"block\",\"pad\":\"" + std::string(17000, 'a') + "\"}";
    const auto hook_oversized = parse_hook_output(oversized_json, 0, false, 0);
    check(!hook_oversized.block && hook_oversized.reason.size() == 512);
    const auto hook_deep = parse_hook_output(
        R"({"decision":"block","x":[[[[[[[[[1]]]]]]]]]})", 0, false, 0);
    check(!hook_deep.block);

    // Verify flat v1 request parsing stays backward compatible and JSON-RPC 2.0 envelopes lift params cleanly.
    // 校验扁平 v1 请求保持向后兼容，且 JSON-RPC 2.0 信封能正确提取 params。
    const auto flat_req = protocol::parse_request(R"({"id":"r1","method":"ask","prompt":"hi","stream":true,"count":2})");
    check(!flat_req.jsonrpc && flat_req.id == "r1" && flat_req.method == "ask" &&
          flat_req.prompt == "hi" && flat_req.stream && flat_req.count == 2);

    const auto rpc_req = protocol::parse_request(
        R"({"jsonrpc":"2.0","id":42,"method":"ask","params":{"versions":[1,2],"schema_version":1,"prompt":"hello","stream":true,"expand_mentions":false,"live":true,"target_id":"t1","approval_id":"a1","decision":"allow_once","reason":"ok","count":3,"attachments":["x.txt"]}})");
    check(rpc_req.jsonrpc && rpc_req.numeric_id && rpc_req.id == "42" && rpc_req.method == "ask" &&
          rpc_req.versions == std::vector<std::uint64_t>({1, 2}) && rpc_req.schema == 1 &&
          rpc_req.prompt == "hello" && rpc_req.stream && !rpc_req.expand_mentions && rpc_req.live &&
          rpc_req.target_id == "t1" && rpc_req.approval_id == "a1" && rpc_req.decision == "allow_once" &&
          rpc_req.reason == "ok" && rpc_req.count == 3 &&
          rpc_req.attachments == std::vector<std::string>({"x.txt"}));

    const auto rpc_str_id = protocol::parse_request(R"({"jsonrpc":"2.0","id":"abc","method":"agents/list"})");
    check(rpc_str_id.jsonrpc && !rpc_str_id.numeric_id && rpc_str_id.id == "abc" && rpc_str_id.method == "agents/list");

    const auto rpc_zero_id = protocol::parse_request(R"({"jsonrpc":"2.0","id":0,"method":"status"})");
    check(rpc_zero_id.jsonrpc && rpc_zero_id.numeric_id && rpc_zero_id.id == "0" && rpc_zero_id.method == "status");
    const auto rpc_neg_id = protocol::parse_request(R"({"jsonrpc":"2.0","id":-23,"method":"status"})");
    check(rpc_neg_id.numeric_id && rpc_neg_id.id == "-23");

    for (const auto* bad_req : {
             R"({"jsonrpc":"1.0","id":"1","method":"status"})",
             R"({"jsonrpc":2.0,"id":"1","method":"status"})",
             R"({"jsonrpc":"2.0","id":"1","method":"status","params":[]})",
             R"({"jsonrpc":"2.0","id":"1","method":"ask","params":{"prompt":"a","prompt":"b"}})",
             R"({"id":1,"method":"status"})",
         }) {
        mint::test::expect_error([&] { static_cast<void>(protocol::parse_request(bad_req)); });
    }

    // Verify JSON-RPC 2.0 result and error envelope formatting including numeric/null IDs and DEL escaping.
    // 校验 JSON-RPC 2.0 result/error 信封格式，涵盖整数/null ID 及 DEL 转义。
    check(format_jsonrpc_result("7", R"({"type":"ok"})") ==
          R"({"jsonrpc":"2.0","id":"7","result":{"type":"ok"}})");
    check(format_jsonrpc_result("7", R"({"type":"ok"})", true) ==
          R"({"jsonrpc":"2.0","id":7,"result":{"type":"ok"}})");
    check(format_jsonrpc_result("0", R"({"type":"ok"})", true) ==
          R"({"jsonrpc":"2.0","id":0,"result":{"type":"ok"}})");
    check(format_jsonrpc_error("-12", -32601, "Method not found", true) ==
          R"({"jsonrpc":"2.0","id":-12,"error":{"code":-32601,"message":"Method not found"}})");
    check(format_jsonrpc_result("", R"({"type":"ok"})") ==
          R"({"jsonrpc":"2.0","id":null,"result":{"type":"ok"}})");
    check(format_jsonrpc_result("7", "not-json") ==
          R"({"jsonrpc":"2.0","id":"7","result":{}})");
    check(format_jsonrpc_result("7", "{\"t\":\"a\x7f\"}") ==
          R"({"jsonrpc":"2.0","id":"7","result":{"t":"a\u007f"}})");
    check(format_jsonrpc_error("7", -32600, "bad\x7fmsg") ==
          R"({"jsonrpc":"2.0","id":"7","error":{"code":-32600,"message":"bad\u007fmsg"}})");
    check(format_jsonrpc_error("", -32603, "boom") ==
          R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"boom"}})");

    // Verify format_agents_json serializes sanitized metadata with DEL/control stripping.
    // 校验 format_agents_json 序列化清洗后的代理元信息并过滤控制字符与 DEL。
    const std::vector<AgentProfile> agents{
        {.name = "reviewer", .source = "project", .description = "Check\x7f" "code"},
    };
    const auto agents_json = format_agents_json(agents, "req-a");
    check(agents_json ==
          R"({"schema_version":1,"request_id":"req-a","type":"agents","agents":[{"name":"reviewer","source":"project","description":"Check?code"}]})");
}
