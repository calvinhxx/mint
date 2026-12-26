#include "anthropic/anthropic_codec.h"
#include "common/context.h"
#include "google/gemini_codec.h"
#include "openai/responses_codec.h"
#include "openai_chat/chat_codec.h"
#include "support/check.h"

#include <nlohmann/json.hpp>

namespace {
using namespace mint;
using mint::test::check;
using mint::test::expect_error;
using Json = nlohmann::json;

const WireCodec& codec_for(Api api) {
    switch (api) {
    case Api::Responses:
    case Api::CompatibleResponses: return responses_wire_codec(api);
    case Api::ChatCompletions: return chat_wire_codec();
    case Api::Messages: return anthropic_wire_codec();
    case Api::Gemini: return gemini_wire_codec();
    }
    return responses_wire_codec(Api::Responses);
}

Json settings() {
    return {{"model", "gpt-6-luna"}, {"instructions", "Work locally."}, {"parallel_tool_calls", true},
            {"tools", Json::array({{{"type", "function"}, {"name", "read_file"}}})}};
}

Turn question() {
    return {.instructions = "Work locally.", .tools = {}, .messages = {{"user", "Inspect the index."}}, .steps = {}};
}

void append(Turn& turn, std::size_t opaque, std::string output, Api api = Api::Responses) {
    const auto id = "call_" + std::to_string(turn.steps.size());
    const std::string text(opaque, 'x');
    auto replay = Json::array();
    if (api == Api::Gemini) {
        replay.push_back({{"text", text}, {"thought", true}});
        replay.push_back({{"functionCall", {{"name", "read_file"}, {"args", Json::object()}}},
                          {"thoughtSignature", "opaque-signature"}});
        replay = Json{{"role", "model"}, {"parts", std::move(replay)}};
    } else if (api == Api::Messages) {
        replay.push_back({{"type", "text"}, {"text", text}});
        replay.push_back({{"type", "tool_use"}, {"id", id}, {"name", "read_file"}, {"input", Json::object()}});
    } else if (api == Api::ChatCompletions) {
        const Json call{{"id", id}, {"type", "function"}, {"function", {{"name", "read_file"}, {"arguments", "{}"}}}};
        replay.push_back({{"role", "assistant"}, {"content", text}, {"tool_calls", Json::array({call})}});
    } else {
        replay.push_back({{"type", "reasoning"}, {"encrypted_content", text}});
        replay.push_back({{"type", "function_call"}, {"call_id", id}, {"name", "read_file"}, {"arguments", "{}"}});
    }
    turn.steps.push_back({{"", {{id, "read_file", {}}}, replay.dump()}, {{id, std::move(output)}}});
}

std::string encode(ContextWindow& window, const Turn& turn, TurnBudget& budget,
                   Json body = settings(), std::string_view base = openai_base, std::size_t target = 1'000'000) {
    return window.encode(std::move(body), turn, target, budget, codec_for(Api::Responses), {}, base);
}

std::uint64_t expected_tokens(std::string_view wire) {
    std::size_t ascii = 0;
    std::size_t non_ascii = 0;
    for (const char raw : wire) {
        if (static_cast<unsigned char>(raw) < 0x80u) ++ascii;
        else ++non_ascii;
    }
    return static_cast<std::uint64_t>((ascii + 2u) / 3u) + static_cast<std::uint64_t>(non_ascii);
}

void file_index_regression() {
    // Use the six settled input counts from the live file-index task and synthetic opaque replay.
    // 使用文件索引实测的六次输入计数，回放中的不透明内容由测试合成。
    TurnBudget budget({.per_request = 2048, .input = 55000, .output = 6000, .nano_usd = 10'000'000,
                       .price = {100, 10, 500, 125, 272000}});
    ContextWindow context;
    auto turn = question();
    std::string prior;
    for (const auto tokens : {1311u, 1402u, 2069u, 2713u, 2906u, 3505u}) {
        prior = encode(context, turn, budget);
        budget.settle({tokens, 0, 100, 0}, true);
        append(turn, 6800, "ok");
    }
    const auto before = budget.snapshot();
    check(before.input == 13906);
    const auto wire = encode(context, turn, budget);
    check(wire.size() + 256 > 55000 - before.input);
    const auto held = budget.snapshot();
    const auto expected = 3505 + (wire.size() - prior.size()) + 256;
    check(held.reserved.input == expected);
    check(held.input <= 55000 && held.nano_usd <= 10'000'000 && held.requests == 7);
    check(held.reserved.nano_usd == expected * 125 + 2048 * 500);
    check(context.report().bytes == wire.size());
    check(context.report().last_input_estimate == expected);
    check(Json::parse(wire).at("input").size() == 19);
    budget.settle({3800, 3200, 140, 0}, true);
    append(turn, 1900, "verified");
    auto final = settings();
    final["tool_choice"] = "none";
    final["parallel_tool_calls"] = false;
    turn.answer_only = true;
    const auto answer = encode(context, turn, budget, final);
    check(budget.snapshot().reserved.input >= 3800 + answer.size() - wire.size() + 256);
    check(budget.snapshot().reserved.input < 10000);
    check(context.report().calibrated_requests > 0);
}

void conservative_fallbacks() {
    const auto fallback = [](auto change) {
        TurnBudget budget;
        ContextWindow context;
        auto turn = question();
        auto body = settings();
        std::string_view base = openai_base;
        encode(context, turn, budget, body, base);
        budget.settle({100, 75, 10}, true);
        append(turn, 700, "ok");
        change(turn, body, base, budget);
        const auto wire = encode(context, turn, budget, body, base);
        check(budget.snapshot().reserved.input == expected_tokens(wire) + 256);
        check(!context.report().calibrated_requests);
    };
    fallback([](Turn& t, auto&, auto&, auto&) { t.messages.front().content[0] = 'X'; });
    fallback([](Turn& t, auto&, auto&, auto&) { t.project_instructions = "New rule"; });
    fallback([](Turn& t, auto&, auto&, auto&) { t.summarizing = true; });
    fallback([](Turn& t, auto&, auto&, auto&) { t.subagent_id = 1; });
    fallback([](auto&, Json& b, auto&, auto&) { b["model"] = "other"; });
    fallback([](auto&, Json& b, auto&, auto&) { b["tools"][0]["name"] = "edit_file"; });
    fallback([](auto&, auto&, auto& base, auto&) { base = "https://example.invalid/v1"; });
    fallback([](auto&, auto&, auto&, TurnBudget& b) {
        b.reserve(100);
        b.settle({50, 0, 10}, true);
    });

    for (bool partial : {true, false}) {
        ContextWindow context;
        TurnBudget budget({.per_request = 128});
        auto turn = question();
        encode(context, turn, budget);
        if (partial) budget.settle_output(100, 10);
        const auto outstanding = budget.snapshot().reserved;
        append(turn, 700, "ok");
        const auto wire = encode(context, turn, budget);
        check(budget.snapshot().reserved.input == outstanding.input + expected_tokens(wire) + 256);
        budget.settle({250, 0, 25}, true);
        check(budget.snapshot().reserved == outstanding);
    }
}

Json protocol_settings(Api api) {
    if (api == Api::Gemini)
        return {{"systemInstruction", {{"parts", Json::array({{{"text", "Work locally."}}})}}}};
    auto body = settings();
    if (api != Api::Responses) body.erase("parallel_tool_calls");
    if (api == Api::ChatCompletions || api == Api::Messages) body.erase("instructions");
    if (api == Api::Messages) {
        body["system"] = "Work locally.";
        body["cache_control"] = {{"type", "ephemeral"}};
    }
    return body;
}

void projection(Api api, bool change_rule) {
    TurnBudget budget({.input = 3800});
    auto turn = question();
    turn.project_instructions = "Keep case.";
    turn.summary.add("Which index?", "The local index.");
    ContextWindow context;
    const auto request = [&] {
        return context.encode(protocol_settings(api), turn, 100000, budget, codec_for(api), {}, openai_base);
    };
    request();
    budget.settle({100, 0, 20}, true);
    append(turn, 200, std::string(1950, 'a'), api);
    const auto prior = request();
    budget.settle({850, 750, 25}, true);
    append(turn, 200, "你好\n\"\\", api);
    if (change_rule) turn.project_instructions = "Keep size.";
    const auto wire = request();
    const auto held = budget.snapshot().reserved.input;
    if (change_rule) {
        check(context.report().shortened == 1);
        check(held == expected_tokens(wire) + 256);
    } else {
        check(wire.size() + 256 > 3800 - 950);
        check(context.report().shortened == 0 && context.report().summary_included);
        check(held == 850 + wire.size() - prior.size() + 256);
    }
    check(budget.snapshot().input <= 3800);
}

void multimodal_budget() {
    // A 1 MiB PNG attachment adds ~1.33 MiB of base64 bytes, which must not blow up window or history.
    // 1 MiB PNG 附件产生约 1.33 MiB base64 字节，不得撑爆上下文窗口或驱逐历史记录。
    const std::size_t raw_png = 1024 * 1024;
    const std::size_t b64_len = ((raw_png + 2) / 3) * 4;
    Attachment image{"screen.png", "image/png", std::string(b64_len, 'A'), raw_png};
    Attachment doc{"spec.pdf", "application/pdf", std::string(4096, 'B'), 4 * 1024 * 1024};

    for (const auto api : {Api::Responses, Api::Messages, Api::ChatCompletions, Api::Gemini}) {
        TurnBudget budget({.per_request = 4096, .input = 100000, .output = 8192});
        ContextWindow context;
        Turn turn = question();
        turn.messages.insert(turn.messages.begin(), {{"user", "prior question"}, {"assistant", "prior answer"}});
        turn.project_instructions = "Keep AGENTS rules.";
        turn.attachments = {image};
        const auto wire = context.encode(protocol_settings(api), turn, 100000, budget,
                                         codec_for(api), {.context = 128000, .input = 100000}, openai_base);
        check(wire.size() > raw_png);
        check(context.report().omitted == 0 && context.report().replayed == 1);
        check(budget.snapshot().reserved.input < 10000);
        check(budget.snapshot().reserved.input >= 1600 + 256);
    }

    // PDF attachment estimates clamp between 1000 and 16000 tokens.
    // PDF 附件 token 估算值限制在 1000 到 16000 之间。
    TurnBudget pdf_budget({.per_request = 4096, .input = 100000, .output = 8192});
    ContextWindow pdf_ctx;
    Turn pdf_turn = question();
    pdf_turn.attachments = {doc};
    static_cast<void>(pdf_ctx.encode(protocol_settings(Api::Responses), pdf_turn, 100000, pdf_budget,
                                     codec_for(Api::Responses), {.context = 128000, .input = 100000}, openai_base));
    check(pdf_budget.snapshot().reserved.input >= 16000 + 256 && pdf_budget.snapshot().reserved.input < 25000);
}

void strict_limits(Api api) {
    const auto reserve = [api](std::uint64_t balance, std::uint64_t expected_cap) {
        // Cross the long-input threshold with the appended replay. Reserve writes and output at the higher tier.
        // 追加的回放跨过长输入阈值。缓存写入和输出均按高价档预留。
        TurnBudget budget({.per_request = 256, .price = {100, 10, 500, 125, 800}}, balance);
        auto turn = question();
        ContextWindow context;
        const auto request = [&] {
            return context.encode(protocol_settings(api), turn, 100000, budget, codec_for(api), {}, openai_base);
        };
        request();
        budget.settle({100, 100, 10, 0}, true);
        append(turn, 2000, "ok", api);
        const auto before = budget.snapshot();
        if (!expected_cap) {
            check(expect_error(request).find("Run cost") != std::string::npos);
            check(budget.snapshot() == before);
            return std::uint64_t{0};
        }
        const auto wire = request();
        const auto hold = budget.snapshot().reserved;
        check(context.report().calibrated_requests == 1 && hold.input > 800);
        const auto body = Json::parse(wire);
        const auto& config = api == Api::Gemini ? body.at("generationConfig") : body;
        check(hold.output == expected_cap && config.at(api_max_tokens_field(api)) == expected_cap);
        check(hold.nano_usd == hold.input * 250 + hold.output * 750);
        check(budget.snapshot().nano_usd <= balance);
        return before.nano_usd + hold.input * 250;
    };
    const auto fixed = reserve(1'000'000, 256);
    reserve(fixed + TurnBudget::minimum_output * 750, TurnBudget::minimum_output);
    reserve(fixed + TurnBudget::minimum_output * 750 - 1, 0);

    TurnBudget budget({.input = 2000});
    ContextWindow context;
    auto turn = question();
    const auto request = [&] {
        return context.encode(protocol_settings(api), turn, 100000, budget, codec_for(api), {}, openai_base);
    };
    request();
    budget.settle({100, 0, 10}, true);
    const auto before = budget.snapshot();
    append(turn, 5000, "ok", api);
    check(expect_error(request).find("input budget") != std::string::npos);
    check(budget.snapshot() == before);
}

void gateway_identity(Api api) {
    constexpr auto endpoint = "https://first.invalid/v1";
    const auto fallback = [&](Api next, std::string_view url, bool change_system) {
        TurnBudget budget;
        ContextWindow context;
        auto turn = question();
        auto body = protocol_settings(api);
        context.encode(body, turn, 100000, budget, codec_for(api), {}, endpoint);
        budget.settle({100, 40, 10}, true);
        append(turn, 700, "ok", next);
        if (change_system) {
            turn.instructions[0] = 'X';
            if (api == Api::Gemini)
                body["systemInstruction"]["parts"][0]["text"] = turn.instructions;
            else if (api != Api::ChatCompletions)
                body[api == Api::Messages ? "system" : "instructions"] = turn.instructions;
        }
        const auto wire = context.encode(body, turn, 100000, budget, codec_for(next), {}, url);
        check(!context.report().calibrated_requests && budget.snapshot().reserved.input == expected_tokens(wire) + 256);
    };
    fallback(api, "https://second.invalid/v1", false);
    fallback(api, endpoint, true);
    fallback(api == Api::Messages ? Api::ChatCompletions : Api::Messages, endpoint, false);

    // Provider-added framing can exceed the entire wire size. Preserve that cost even without cache details.
    // 服务端额外封装可能使计数超过整个请求字节数。即便没有缓存明细，也要保留这部分成本。
    ContextWindow context;
    auto turn = question();
    TurnBudget budget;
    auto body = protocol_settings(api);
    const auto first = context.encode(body, turn, 100000, budget, codec_for(api), {}, endpoint);
    budget.settle({2000, 0, 10}, false);
    append(turn, 500, "ok", api);
    const auto second = context.encode(body, turn, 100000, budget, codec_for(api), {}, endpoint);
    check(first.size() < 2000 && budget.snapshot().reserved.input == 2000 + second.size() - first.size() + 256);

    if (api == Api::Messages || api == Api::Gemini) return;
    budget.settle({2100, 500, 10}, true);
    turn.answer_only = true;
    body.erase("tools");
    append(turn, 500, "ok", api);
    const auto last = context.encode(body, turn, 100000, budget, codec_for(api), {}, endpoint);
    auto previous = Json::parse(second);
    previous.erase("tools");
    check(budget.snapshot().reserved.input == 2100 + last.size() - previous.dump().size() + 256);
}
void token_estimation_and_cache_features() {
    // Verify ASCII source code avoids 3x overestimation while UTF-8/CJK stays conservative.
    // 验证 ASCII 源代码避免 3 倍高估，而 UTF-8/CJK 仍保持每字节 1 token 的保守估算。
    {
        TurnBudget ascii_budget;
        ContextWindow ascii_ctx;
        Turn ascii_turn = question();
        ascii_turn.messages.back().content = std::string(900, 'a');
        const auto ascii_wire = encode(ascii_ctx, ascii_turn, ascii_budget);
        const auto ascii_est = ascii_budget.snapshot().reserved.input;
        check(ascii_est == expected_tokens(ascii_wire) + 256 && ascii_est * 2 < ascii_wire.size() + 256);

        TurnBudget cjk_budget;
        ContextWindow cjk_ctx;
        Turn cjk_turn = question();
        std::string cjk;
        for (int i = 0; i < 300; ++i) cjk += "你";
        cjk_turn.messages.back().content = cjk;
        const auto cjk_wire = encode(cjk_ctx, cjk_turn, cjk_budget);
        check(cjk_budget.snapshot().reserved.input == expected_tokens(cjk_wire) + 256);
        check(cjk_budget.snapshot().reserved.input > 900 + 256);
    }

    // Verify historical tool traces are dropped oldest-first before full history pairs.
    // 验证上下文受压时优先丢弃最早的历史工具轨迹，再淘汰完整历史问答对。
    {
        Turn turn;
        turn.instructions = "Work.";
        turn.messages = {{"user", "q0"}, {"assistant", "a0"},
                         {"user", "q1"}, {"assistant", "a1"},
                         {"user", "current"}};
        turn.history_traces = {
            {{"read_file", "src/a.cpp", false, std::string(140, 'x')}},
            {{"edit_file", "src/b.cpp", true, "mismatch"}},
        };
        TurnBudget budget;
        ContextWindow ctx;
        const auto full_wire = encode(ctx, turn, budget, settings(), openai_base, 100000);
        const auto full_json = Json::parse(full_wire);
        check(full_json.at("input").at(1).at("content").get<std::string>().find("[Prior actions:") == 0);

        TurnBudget tight_budget;
        ContextWindow tight_ctx;
        const auto target = full_wire.size() - 60;
        const auto trimmed_wire = encode(tight_ctx, turn, tight_budget, settings(), openai_base, target);
        const auto trimmed_json = Json::parse(trimmed_wire);
        check(tight_ctx.report().omitted == 0);
        check(trimmed_json.at("input").at(1).at("content").get<std::string>() == "a0");
        check(trimmed_json.at("input").at(3).at("content").get<std::string>().find("[Prior actions:") == 0);
    }

    // Verify dynamically loaded directory rules attach at the latest step instead of message [0].
    // 验证动态加载的目录规则附加在最新步骤，不修改消息 [0] 前缀。
    {
        Turn turn = question();
        turn.project_instructions = "Root rule.";
        append(turn, 20, "file bytes", Api::Responses);
        turn.dynamic_instructions.push_back({"sub/AGENTS.md", "Subdir rule."});
        TurnBudget budget;
        ContextWindow ctx;
        const auto wire = encode(ctx, turn, budget, settings(), openai_base, 100000);
        const auto body = Json::parse(wire);
        const auto& input = body.at("input");
        check(input.at(0).dump().find("Subdir rule.") == std::string::npos);
        check(input.back().dump().find("Subdir rule.") != std::string::npos);
        check(ctx.report().project_sources.size() == 2);
    }
}

void midturn_compaction_and_local_overflow() {
    // Verify shrinking turn.messages while !turn.steps.empty() resets omitted offsets cleanly.
    // 验证步骤非空期间压缩 turn.messages 会重置省略偏移量，不发生下溢或丢弃用户提问。
    Turn turn;
    turn.instructions = "Work.";
    turn.messages = {{"user", "q0 " + std::string(1200, 'a')}, {"assistant", "a0"},
                     {"user", "q1 " + std::string(1200, 'b')}, {"assistant", "a1"},
                     {"user", "current question"}};
    TurnBudget budget({.per_request = 128, .input = 100000, .output = 4096});
    ContextWindow ctx;
    static_cast<void>(ctx.encode(settings(), turn, 2000, budget, codec_for(Api::Responses),
                                 {.context = 10000, .input = 8000}, openai_base));
    budget.settle({500, 0, 20}, true);
    append(turn, 100, "step output", Api::Responses);
    static_cast<void>(ctx.encode(settings(), turn, 2000, budget, codec_for(Api::Responses),
                                 {.context = 10000, .input = 8000}, openai_base));
    budget.release_pending();
    // Simulate agent.cpp compacting turn.messages and retrying the same step.
    // 模拟 agent.cpp 压缩 turn.messages 后对同一步发起重试。
    turn.messages.erase(turn.messages.begin(), turn.messages.end() - 1);
    const auto retried = ctx.encode(settings(), turn, 2000, budget, codec_for(Api::Responses),
                                    {.context = 10000, .input = 8000}, openai_base);
    check(ctx.report().omitted == 0 && ctx.report().replayed == 0);
    check(retried.find("current question") != std::string::npos);

    // Local input-window overflow throws ContextLengthExceeded so agent recovery can run.
    // 本地预估超过模型输入窗口时必须抛出 ContextLengthExceeded，以便代理层触发压缩恢复。
    Turn huge = question();
    huge.messages.back().content = std::string(4000, 'z');
    TurnBudget tiny_budget({.per_request = 64, .input = 100000, .output = 4096});
    ContextWindow tiny_ctx;
    bool caught_context = false;
    try {
        static_cast<void>(tiny_ctx.encode(settings(), huge, 100000, tiny_budget, codec_for(Api::Responses),
                                          {.context = 500, .input = 300}, openai_base));
    } catch (const ContextLengthExceeded&) {
        caught_context = true;
    }
    check(caught_context, "Expected ContextLengthExceeded on local window overflow");
}
} // namespace（匿名命名空间）

int main() {
    file_index_regression();
    conservative_fallbacks();
    multimodal_budget();
    token_estimation_and_cache_features();
    midturn_compaction_and_local_overflow();
    for (const auto api : {Api::Responses, Api::CompatibleResponses, Api::ChatCompletions, Api::Messages, Api::Gemini}) {
        projection(api, false);
        projection(api, true);
        strict_limits(api);
        if (api != Api::Responses) gateway_identity(api);
    }
}
