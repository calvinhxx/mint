#include "core/cancellation.h"
#include "tools/tool_registry.h"
#include "support/check.h"

#include <chrono>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace {
using mint::test::check;

void expect_invalid(auto register_tool) {
    try {
        register_tool();
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::logic_error("Invalid tool registration accepted");
}

void cancellation() {
    using namespace mint;
    ToolRegistry registry;
    ToolRegistry::TurnCache cache;
    int runs = 0;
    registry.add({"task", "Finish work", {}, true}, [&](const ToolArguments&) {
        if (++runs == 1) throw Cancelled{};
        return "ok";
    });
    auto expect_cancelled = [&](const std::function<bool()>& cancelled) {
        try {
            registry.execute({"stop", "task", {}}, &cache, cancelled);
            throw std::logic_error("Expected cancellation");
        } catch (const Cancelled&) {}
    };
    expect_cancelled({});
    expect_cancelled([&] { return runs == 2; });
    const auto result = registry.execute({"retry", "task", {}}, &cache);
    check(runs == 3 && !result.reused && result.output == "ok");
    expect_cancelled([] { return true; });
    check(registry.execute({"again", "task", {}}, &cache).reused && runs == 3);
}

void parallel_diagnostics() {
    using namespace mint;
    ToolRegistry tools;
    ToolRegistry::TurnCache cache;
    const auto denied = std::make_error_code(std::errc::permission_denied);
    tools.add({.name = "read", .description = "Read a file",
               .parameters = {{"path", ParameterType::String, "Path", std::string{"default"}}},
               .reusable = true, .parallel = true}, [&](const ToolArguments& args) {
        const auto& path = std::get<std::string>(args.at("path"));
        if (path == "private") throw std::filesystem::filesystem_error("read", "/hidden/file", denied);
        return path;
    });
    const std::vector<ToolCall> calls{
        {"blocked", "read", {{"path", "private"}}}, {"ok", "read", {{"path", nullptr}}}
    };
    const auto results = tools.parallel_reads(calls, cache, {}, [&](auto, auto) {
        tools.add({"late", "Registered before workers launch", {}}, [](const auto&) { return "late"; });
    });
    check(results.size() == 2 && results[0].failed && results[0].output == denied.message());
    check(results[0].call_id == "blocked" && results[1].call_id == "ok" && results[1].output == "default");
    for (const auto& result : results) check(result.duration && result.duration->count() >= 0);
    check(tools.execute(calls[0], &cache).failed);
    const auto again = tools.execute({"again", "read", {}}, &cache);
    check(again.reused_from == "ok" && !again.duration);
}

void write_access() {
    using namespace mint;
    ToolRegistry tools;
    ToolRegistry::TurnCache cache;
    bool approved = false;
    int version = 0;
    auto read = [&](const ToolArguments&) { return std::to_string(version); };
    auto write = [&](const ToolArguments&, const std::function<bool()>& cancelled) {
        if (!approved) throw std::runtime_error("Write denied");
        check_cancelled(cancelled);
        return std::to_string(++version);
    };
    const ToolSpec declared{"edit", "Edit", {}, false, ToolAccess::Write};
    auto targeted = declared;
    targeted.target = ToolPath::Existing;
    expect_invalid([&] { tools.add_write(targeted, write); });
    targeted.parameters = {{"path", ParameterType::String, "Target", std::string{"."}}};
    expect_invalid([&] { tools.add_write(targeted, write); });
    targeted.parameters = {{"path", ParameterType::Integer, "Target"}};
    expect_invalid([&] { tools.add_write(targeted, write); });
    targeted.parameters = {{"path", ParameterType::String, "Target"}};
    targeted.access = ToolAccess::ReadOnly;
    targeted.target = ToolPath::Create;
    expect_invalid([&] { tools.add(targeted, read); });
    expect_invalid([&] { tools.add(declared, read); });
    expect_invalid([&] { tools.add_cancellable(declared, write); });
    expect_invalid([&] { tools.add_write({"edit", "Edit", {}, true}, write); });
    auto parallel = declared;
    parallel.parallel = true;
    expect_invalid([&] { tools.add_write(parallel, write); });
    auto delegated = declared;
    delegated.delegatable = true;
    expect_invalid([&] { tools.add_write(delegated, write); });
    expect_invalid([&] { tools.add_write(declared, {}); });
    tools.add({"read", "Read", {}, true}, read);
    tools.add({"list", "List", {}, true}, read);
    tools.add_write({"edit", "Edit", {}}, write);
    expect_invalid([&] { tools.add_write(declared, write); });
    const auto specs = tools.describe();
    check(specs.size() == 3 && specs[0].access == ToolAccess::ReadOnly);
    check(specs[2].access == ToolAccess::Write && !specs[2].reusable);

    check(tools.execute({"before", "read", {}}, &cache).output == "0");
    check(tools.execute({"entries", "list", {}}, &cache).output == "0");
    check(tools.execute({"denied", "edit", {}}, &cache).failed);
    approved = true;
    check(tools.execute({"bad", "edit", {{"extra", true}}}, &cache).failed);
    auto interrupt = [&](const std::function<bool()>& cancelled) {
        try {
            tools.execute({"stop", "edit", {}}, &cache, cancelled);
            throw std::logic_error("Expected write cancellation");
        } catch (const Cancelled&) {}
    };
    int polls = 0;
    interrupt([&] { return ++polls == 2; });
    check(version == 0 && !tools.execute({"cached", "read", {}}, &cache).reused);

    check(tools.execute({"one", "edit", {}}, &cache).output == "1");
    check(tools.execute({"after", "read", {}}, &cache).output == "1");
    check(tools.execute({"changed", "list", {}}, &cache).output == "1");
    check(tools.execute({"two", "edit", {}}, &cache).output == "2");
    check(tools.execute({"fresh", "read", {}}, &cache).output == "2");
    interrupt([&] { return version == 3; });
    check(tools.execute({"committed", "read", {}}, &cache).output == "3");
    tools.add_write({"partial", "Partial", {}}, [&](const auto&, const auto&) -> std::string {
        ++version;
        throw std::runtime_error("Failure after commit");
    });
    check(tools.execute({"partial", "partial", {}}, &cache).failed);
    check(tools.execute({"changed-again", "read", {}}, &cache).output == "4");
}

void command_access() {
    using namespace mint;
    ToolRegistry tools;
    ToolRegistry::TurnCache cache;
    int version = 0;
    const auto run = [&](const ToolArguments&, const std::function<bool()>&) {
        if (++version == 1) throw std::runtime_error("Command failed after writing");
        if (version == 2) throw Cancelled{};
        return "done";
    };
    const ToolSpec command{"run", "Run a command", {}, false, ToolAccess::Execute};
    expect_invalid([&] { tools.add_cancellable(command, run); });
    expect_invalid([&] { tools.add_write(command, run); });
    expect_invalid([&] { tools.add_command({"run", "Run", {}, true}, run); });
    auto parallel = command;
    parallel.parallel = true;
    expect_invalid([&] { tools.add_command(parallel, run); });
    auto delegated = command;
    delegated.delegatable = true;
    expect_invalid([&] { tools.add_command(delegated, run); });
    tools.add_command(command, run);
    tools.add({"read", "Read", {}, true}, [&](const auto&) { return std::to_string(version); });
    const auto read = [&] { return tools.execute({"r", "read", {}}, &cache); };
    const auto execute = [&] { return tools.execute({"x", "run", {}}, &cache); };
    check(read().output == "0" && read().reused);
    check(execute().failed && read().output == "1");
    try {
        execute();
        throw std::logic_error("Expected command cancellation");
    } catch (const Cancelled&) {}
    check(read().output == "2");
    check(execute().output == "done" && read().output == "3");
    check(execute().output == "done" && version == 4);
}
} // namespace（匿名命名空间）

int main() {
    using namespace mint;
    using std::int64_t;
    cancellation();
    parallel_diagnostics();
    write_access();
    command_access();
    ToolRegistry registry;
    int runs = 0;
    const ToolSpec spec{"repeat", "Repeat a word", {
        {"word", ParameterType::String, "Word to repeat"},
        {"count", ParameterType::Integer, "Copies", int64_t{1}, IntegerRange{1, 3}},
        {"shout", ParameterType::Boolean, "Append !", false},
    }};
    auto repeat = [&](const ToolArguments& args) {
        ++runs;
        std::string text;
        for (int64_t i = 0; i < std::get<int64_t>(args.at("count")); ++i)
            text += std::get<std::string>(args.at("word"));
        if (std::get<bool>(args.at("shout"))) text += '!';
        return text;
    };
    registry.add(spec, repeat);
    expect_invalid([&] { registry.add(spec, repeat); });
    auto bad = spec;
    bad.name = "bad";
    bad.parameters[1].fallback = true;
    expect_invalid([&] { registry.add(bad, repeat); });
    bad.parameters[1].fallback = int64_t{4};
    expect_invalid([&] { registry.add(bad, repeat); });
    const auto specs = registry.describe();
    check(specs.size() == 1 && specs[0].name == "repeat" && specs[0].parameters.size() == 3);
    const auto& count = specs[0].parameters[1];
    check(count.type == ParameterType::Integer && count.range && count.range->max == 3);
    check(count.fallback && std::get<int64_t>(*count.fallback) == 1);

    auto success = [&](const ToolArguments& args, const std::string& expected) {
        auto result = registry.execute({"ok", "repeat", args});
        check(!result.failed && result.call_id == "ok" && result.output == expected);
        check(result.duration && result.duration->count() >= 0);
    };
    success({{"word", "go"}}, "go");
    success({{"word", "go"}, {"count", nullptr}, {"shout", nullptr}}, "go");
    success({{"word", "go"}, {"count", int64_t{3}}, {"shout", true}}, "gogogo!");

    auto failure = [&](const ToolCall& call) {
        auto result = registry.execute(call);
        check(result.failed && result.call_id == call.id && !result.output.empty() && !result.duration);
    };
    failure({"missing", "repeat", {}});
    failure({"null", "repeat", {{"word", nullptr}}});
    failure({"extra", "repeat", {{"word", "go"}, {"extra", true}}});
    failure({"type", "repeat", {{"word", "go"}, {"shout", "true"}}});
    failure({"low", "repeat", {{"word", "go"}, {"count", int64_t{0}}}});
    failure({"high", "repeat", {{"word", "go"}, {"count", int64_t{4}}}});
    failure({"unknown", "absent", {}});
    check(runs == 3);

    registry.add({"broken", "Always fails", {}}, [](const ToolArguments&) -> std::string {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        throw std::runtime_error("Tool failed");
    });
    const auto broken = registry.execute({"exception", "broken", {}});
    check(broken.failed && broken.call_id == "exception" && broken.output == "Tool failed");
    check(broken.duration && *broken.duration >= std::chrono::milliseconds(1));

    ToolRegistry::TurnCache cache;
    const ToolArguments plain{{"word", "go"}};
    check(!registry.execute({"a", "repeat", plain}, &cache).reused);
    check(!registry.execute({"b", "repeat", plain}, &cache).reused && runs == 5);

    auto reusable = spec;
    reusable.reusable = true;
    reusable.name = "read";
    registry.add(reusable, repeat);
    reusable.name = "other";
    registry.add(reusable, repeat);
    auto original = registry.execute({"call_1", "read", plain}, &cache);
    check(!original.failed && !original.reused && original.output == "go");
    auto same = registry.execute({"call_2", "read", {{"word", "go"}, {"count", nullptr}, {"shout", false}}}, &cache);
    check(same.reused && !same.duration && !same.failed && same.call_id == "call_2" &&
          same.output == "Reused result from call_id=call_1." && runs == 6);
    check(!registry.execute({"call_3", "other", plain}, &cache).reused && runs == 7);
    check(registry.execute({"bad", "read", {{"word", "go"}, {"extra", true}}}, &cache).failed);
    check(runs == 7);

    int attempts = 0;
    registry.add({"retry", "Fail once", {}, true}, [&](const auto&) {
        if (++attempts == 1) throw std::runtime_error("Retry");
        return std::string(16000, 'x');
    });
    check(registry.execute({"fail", "retry", {}}, &cache).failed);
    check(registry.execute({std::string(1000, 'y'), "retry", {}}, &cache).output.size() == 16000);
    const auto retry = registry.execute({"again", "retry", {}}, &cache);
    check(retry.reused && !retry.failed && attempts == 2);
    check(retry.output == "Reused the earlier result for these arguments.");

    // Generic arrays, nested objects and enum validation.
    // 通用数组、嵌套对象与枚举约束校验。
    auto entry_schema = std::make_shared<const Parameter>(Parameter{
        .name = "entry",
        .type = ParameterType::Object,
        .properties = {
            {.name = "name", .type = ParameterType::String},
            {.name = "mode", .type = ParameterType::String, .fallback = std::string{"read"},
             .allowed_values = {"read", "write"}},
        },
    });
    const ToolSpec structured{"batch", "Batch", {
        {.name = "tags", .type = ParameterType::Array, .min_items = 1, .max_items = 2,
         .items = std::make_shared<const Parameter>(Parameter{.type = ParameterType::String})},
        {.name = "entries", .type = ParameterType::Array, .min_items = 1, .items = entry_schema},
    }};
    expect_invalid([&] {
        registry.add({"bad_array", "Bad", {{.name = "x", .type = ParameterType::Array}}},
                     [](const auto&) { return ""; });
    });
    expect_invalid([&] {
        ToolRegistry::validate({"bad_array", "Bad", {{.name = "x", .type = ParameterType::Array}}},
                               {{"x", ToolBox<ToolArray>(ToolArray{{"item"}})}});
    });
    expect_invalid([&] {
        registry.add({"duplicate", "Bad", {{.name = "obj", .type = ParameterType::Object,
                       .properties = {{.name = "x", .type = ParameterType::String},
                                      {.name = "x", .type = ParameterType::Integer}}}}},
                     [](const auto&) { return ""; });
    });
    expect_invalid([&] {
        registry.add({"bad_enum", "Bad", {{.name = "x", .type = ParameterType::String,
                      .allowed_values = {"a", "a"}}}}, [](const auto&) { return ""; });
    });
    expect_invalid([&] {
        registry.add({"bad_enum_fallback", "Bad", {{.name = "x", .type = ParameterType::String,
                      .fallback = std::string{"c"}, .allowed_values = {"a", "b"}}}},
                     [](const auto&) { return ""; });
    });
    registry.add(structured, [](const ToolArguments& args) {
        const auto& entries = *std::get<ToolBox<ToolArray>>(args.at("entries"));
        const auto& first = *std::get<ToolBox<ToolObject>>(entries.items[0]);
        return std::get<std::string>(first.fields.at("name")) + ":" + std::get<std::string>(first.fields.at("mode"));
    });
    const auto make_entry = [](const std::string& name, ToolValue mode) {
        return ToolBox<ToolObject>(ToolObject{{{"name", name}, {"mode", std::move(mode)}}});
    };
    const auto ok_batch = registry.execute({"b1", "batch", {
        {"tags", ToolBox<ToolArray>(ToolArray{{"a"}})},
        {"entries", ToolBox<ToolArray>(ToolArray{{make_entry("item", nullptr)}})},
    }});
    check(!ok_batch.failed && ok_batch.output == "item:read");
    check(registry.execute({"b2", "batch", {
        {"tags", ToolBox<ToolArray>(ToolArray{})},
        {"entries", ToolBox<ToolArray>(ToolArray{{make_entry("item", "read")}})},
    }}).failed);
    check(registry.execute({"b3", "batch", {
        {"tags", ToolBox<ToolArray>(ToolArray{{"a"}})},
        {"entries", ToolBox<ToolArray>(ToolArray{{make_entry("item", "exec")}})},
    }}).failed);
    check(registry.execute({"b4", "batch", {
        {"tags", ToolBox<ToolArray>(ToolArray{{"a"}})},
        {"entries", ToolBox<ToolArray>(ToolArray{{ToolBox<ToolObject>(ToolObject{{{"name", "item"}, {"extra", true}}})}})},
    }}).failed);

    // Floating-point Number parameter validation, Integer strictness, and action hash canonicalization.
    // 浮点数 Number 参数校验、Integer 严格拒收浮点以及动作哈希规范化。
    Parameter score_param{.name = "score", .type = ParameterType::Number, .description = "Score"};
    score_param.number_range = NumberRange{0.0, 1.0};
    registry.add({"rate", "Rate", {score_param}}, [](const ToolArguments& args) {
        return std::to_string(std::get<double>(args.at("score")));
    });
    check(!registry.execute({"n1", "rate", {{"score", 0.5}}}).failed);
    check(!registry.execute({"n2", "rate", {{"score", std::int64_t{1}}}}).failed);
    check(registry.execute({"n3", "rate", {{"score", 1.5}}}).failed);
    check(registry.execute({"n4", "rate", {{"score", std::numeric_limits<double>::quiet_NaN()}}}).failed);
    check(registry.execute({"n5", "rate", {{"score", std::numeric_limits<double>::infinity()}}}).failed);
    check(registry.execute({"n6", "rate", {{"score", std::string{"0.5"}}}}).failed);
    registry.add({"only_int", "Int", {{"n", ParameterType::Integer, "N"}}}, [](const ToolArguments&) { return "ok"; });
    check(registry.execute({"i1", "only_int", {{"n", 1.5}}}).failed);
    check(ToolRegistry::action_id("rate", {{"score", -0.0}}) == ToolRegistry::action_id("rate", {{"score", 0.0}}));
    check(ToolRegistry::action_id("rate", {{"score", 0.0}}) != ToolRegistry::action_id("rate", {{"score", 1.0}}));
}
