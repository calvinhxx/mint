#include "common/tool_json.h"
#include "support/check.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <variant>

using mint::test::check;

int main() {
    using namespace mint;
    using Json = nlohmann::json;
    const ToolSpec read{"read", "Read", {{"path", ParameterType::String, "Path"},
                                        {"limit", ParameterType::Integer, "Lines", std::int64_t{1},
                                         IntegerRange{1, 200}}}};
    const auto strict = tool_schema(read, true);
    const auto optional = tool_schema(read, false);
    check(strict.at("required") == Json::array({"path", "limit"}));
    check(optional.at("required") == Json::array({"path"}));
    check(strict.at("properties") == optional.at("properties"));
    check(strict.at("properties").at("limit").at("maximum") == 200);
    check(strict.at("additionalProperties") == false);

    const auto args = decode_arguments(
        Json::parse(R"({"limit":1.0,"path":"src","ratio":1.25,"overflow":18446744073709551615,"unset":null})"));
    check(std::get<std::int64_t>(args.at("limit")) == 1);
    check(std::get<std::string>(args.at("path")) == "src");
    check(std::get<double>(args.at("ratio")) == 1.25);
    check(std::holds_alternative<std::monostate>(args.at("overflow")));
    check(std::holds_alternative<std::nullptr_t>(args.at("unset")));

    Parameter weight{.name = "weight", .type = ParameterType::Number, .description = "Weight"};
    weight.number_range = NumberRange{0.0, 1.0};
    const ToolSpec scored{"score", "Score", {weight}};
    const auto score_schema = tool_schema(scored, true);
    check(score_schema.at("properties").at("weight").at("type") == "number");
    check(score_schema.at("properties").at("weight").at("minimum") == 0.0);
    check(score_schema.at("properties").at("weight").at("maximum") == 1.0);

    // Exercise generic recursive arrays, objects, enums and nested fallback flags.
    // 验证通用递归数组、对象、枚举与嵌套默认值字段的 schema 生成与解码。
    auto element = std::make_shared<const Parameter>(Parameter{
        .name = "item",
        .type = ParameterType::Object,
        .properties = {
            {.name = "label", .type = ParameterType::String},
            {.name = "mode", .type = ParameterType::String, .fallback = std::string{"fast"},
             .allowed_values = {"fast", "full"}},
        },
    });
    const ToolSpec batch{"batch", "Batch", {
        {.name = "paths", .type = ParameterType::Array, .description = "Paths",
         .min_items = 1, .max_items = 4,
         .items = std::make_shared<const Parameter>(Parameter{.type = ParameterType::String})},
        {.name = "items", .type = ParameterType::Array, .items = std::move(element)},
    }};
    const auto batch_strict = tool_schema(batch, true);
    const auto batch_optional = tool_schema(batch, false);
    check(batch_strict.at("properties").at("paths").at("minItems") == 1);
    check(batch_strict.at("properties").at("paths").at("maxItems") == 4);
    check(batch_strict.at("properties").at("paths").at("items").at("type") == "string");
    const auto& strict_item = batch_strict.at("properties").at("items").at("items");
    const auto& optional_item = batch_optional.at("properties").at("items").at("items");
    check(strict_item.at("additionalProperties") == false);
    check(strict_item.at("required") == Json::array({"label", "mode"}));
    check(optional_item.at("required") == Json::array({"label"}));
    check(strict_item.at("properties").at("mode").at("enum") == Json::array({"fast", "full"}));
    check(strict_item.at("properties").at("mode").at("type") == Json::array({"string", "null"}));

    const auto nested = decode_arguments(Json::parse(R"({"paths":["a","b"],"items":[{"label":"x","mode":null}]})"));
    const auto& paths = *std::get<ToolBox<ToolArray>>(nested.at("paths"));
    check(paths.items.size() == 2 && std::get<std::string>(paths.items[1]) == "b");
    const auto& entries = *std::get<ToolBox<ToolArray>>(nested.at("items"));
    const auto& first = *std::get<ToolBox<ToolObject>>(entries.items[0]);
    check(std::get<std::string>(first.fields.at("label")) == "x");
    check(std::holds_alternative<std::nullptr_t>(first.fields.at("mode")));

    // Empty arguments normalize to {}; malformed or non-object JSON fails closed by throwing.
    // 空参数归一化为 {}；格式错误或非对象 JSON 按失败关闭策略抛错拒绝。
    const auto empty_call = decode_tool_call("c1", "ping", "");
    check(empty_call.id == "c1" && empty_call.name == "ping" && empty_call.arguments.empty());
    const auto blank_call = decode_tool_call("c2", "ping", " \t\r\n ");
    check(blank_call.arguments.empty());
    mint::test::expect_error([] { static_cast<void>(decode_tool_call("c3", "ping", "{broken")); });
    mint::test::expect_error([] { static_cast<void>(decode_tool_call("c4", "ping", "[1,2]")); });
}
