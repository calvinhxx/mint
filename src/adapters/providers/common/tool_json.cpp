#include "common/tool_json.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace mint {
namespace {

using Json = nlohmann::json;
constexpr std::size_t max_value_depth = 8;
constexpr std::size_t max_array_items = 1024;
constexpr std::size_t max_object_fields = 256;

const char* json_type(ParameterType type) {
    switch (type) {
    case ParameterType::String: return "string";
    case ParameterType::Integer: return "integer";
    case ParameterType::Number: return "number";
    case ParameterType::Boolean: return "boolean";
    case ParameterType::Array: return "array";
    case ParameterType::Object: return "object";
    }
    throw std::logic_error("Unsupported parameter type");
}

ToolValue decode_value(const Json& value, std::size_t depth = 0) {
    if (value.is_null()) return nullptr;
    if (value.is_string()) return value.get<std::string>();
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_array()) {
        if (depth >= max_value_depth || value.size() > max_array_items) return std::monostate{};
        ToolArray array;
        array.items.reserve(value.size());
        for (const auto& item : value) array.items.push_back(decode_value(item, depth + 1));
        return ToolBox<ToolArray>(std::move(array));
    }
    if (value.is_object()) {
        if (depth >= max_value_depth || value.size() > max_object_fields) return std::monostate{};
        ToolObject object;
        for (const auto& [name, item] : value.items()) object.fields.emplace(name, decode_value(item, depth + 1));
        return ToolBox<ToolObject>(std::move(object));
    }
    // JSON integer tokens can carry more precision than a double.
    // JSON 整数的精度可能超出 double 的精确表示范围。
    if (value.is_number_unsigned()) {
        const auto number = value.get<std::uint64_t>();
        if (number > std::numeric_limits<std::int64_t>::max()) return std::monostate{};
        return static_cast<std::int64_t>(number);
    }
    if (value.is_number_integer()) return value.get<std::int64_t>();
    if (value.is_number_float()) {
        const auto number = value.get<double>();
        if (!std::isfinite(number)) return std::monostate{};
        // Preserve integral doubles within ±(2^53 - 1) as int64 so Integer params accept 1.0.
        // 将 ±(2^53 - 1) 内的整数浮点保留为 int64，使 Integer 参数可接受 1.0。
        constexpr double max_exact_integer = 9007199254740991.0;
        if (std::abs(number) <= max_exact_integer && number == std::trunc(number))
            return static_cast<std::int64_t>(number);
        return number;
    }
    return std::monostate{};
}

Json parameter_schema(const Parameter& param, bool strict) {
    const auto type = json_type(param.type);
    Json field{{"type", type}};
    if (!param.description.empty()) field["description"] = param.description;
    // Strict mode requires every key. Null selects the registry's default.
    // 严格模式要求提供所有字段。传入 null 时使用注册表中的默认值。
    if (param.fallback) field["type"] = Json::array({type, "null"});
    if (!param.allowed_values.empty()) field["enum"] = param.allowed_values;
    if (param.range) {
        field["minimum"] = param.range->min;
        field["maximum"] = param.range->max;
    } else if (param.number_range) {
        field["minimum"] = param.number_range->min;
        field["maximum"] = param.number_range->max;
    }
    if (param.type == ParameterType::Array) {
        if (param.min_items) field["minItems"] = *param.min_items;
        if (param.max_items) field["maxItems"] = *param.max_items;
        if (param.items) field["items"] = parameter_schema(*param.items, strict);
    }
    if (param.type == ParameterType::Object) {
        auto properties = Json::object();
        auto required = Json::array();
        for (const auto& prop : param.properties) {
            properties[prop.name] = parameter_schema(prop, strict);
            if (strict || !prop.fallback) required.push_back(prop.name);
        }
        field["properties"] = std::move(properties);
        field["required"] = std::move(required);
        field["additionalProperties"] = false;
    }
    return field;
}

} // namespace（匿名命名空间）

Json tool_schema(const ToolSpec& tool, bool strict) {
    auto properties = Json::object();
    auto required = Json::array();
    for (const auto& param : tool.parameters) {
        properties[param.name] = parameter_schema(param, strict);
        if (strict || !param.fallback) required.push_back(param.name);
    }
    return {{"type", "object"}, {"properties", std::move(properties)},
            {"required", std::move(required)}, {"additionalProperties", false}};
}

bool is_strict_json_schema(const Json& schema) {
    if (!schema.is_object()) return false;
    const auto type_it = schema.find("type");
    const bool is_object = (type_it != schema.end() && type_it->is_string() && *type_it == "object") ||
                           (type_it != schema.end() && type_it->is_array() &&
                            std::ranges::find(*type_it, Json("object")) != type_it->end());
    if (is_object) {
        const auto add_it = schema.find("additionalProperties");
        if (add_it == schema.end() || !add_it->is_boolean() || add_it->get<bool>()) return false;
        const auto props_it = schema.find("properties");
        if (props_it != schema.end()) {
            if (!props_it->is_object()) return false;
            const auto req_it = schema.find("required");
            if (req_it == schema.end() || !req_it->is_array()) return false;
            for (const auto& [name, child] : props_it->items()) {
                if (std::ranges::find(*req_it, Json(name)) == req_it->end()) return false;
                if (!is_strict_json_schema(child)) return false;
            }
        }
    }
    if (const auto items_it = schema.find("items"); items_it != schema.end() && items_it->is_object()) {
        if (!is_strict_json_schema(*items_it)) return false;
    }
    return true;
}

ToolArguments decode_arguments(const Json& args) {
    if (!args.is_object()) throw std::runtime_error("Expected a JSON object for tool arguments");
    ToolArguments arguments;
    for (const auto& [name, value] : args.items())
        arguments.emplace(name, decode_value(value));
    return arguments;
}

ToolCall decode_tool_call(std::string id, std::string name, std::string_view raw_json_arguments) {
    // Treat empty or whitespace-only arguments as an empty object for compatible gateways.
    // 兼容网关对无参工具可能返回空串或空白串，统一视为 {}。
    if (raw_json_arguments.find_first_not_of(" \t\r\n") == std::string_view::npos)
        return {std::move(id), std::move(name), {}};
    Json parsed;
    try {
        parsed = Json::parse(raw_json_arguments);
    } catch (const Json::exception&) {
        // Avoid exposing raw argument bytes from parser diagnostics.
        // 避免解析器诊断信息泄露原始工具参数字节。
        throw std::runtime_error("Invalid JSON in tool call arguments");
    }
    return {std::move(id), std::move(name), decode_arguments(parsed)};
}

} // namespace mint（命名空间结束）
