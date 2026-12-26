#include "tools/tool_registry.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

constexpr std::size_t max_schema_depth = 8;

ToolValue normalize_value(const Parameter& p, const ToolValue& value, std::size_t depth);

// Top-level arguments and nested object fields share the same defaults and type rules.
// 顶层参数和嵌套对象字段使用相同的默认值与类型规则。
ToolArguments normalize_fields(const std::string& owner, const std::vector<Parameter>& parameters,
                               const ToolArguments& fields, std::size_t depth) {
    for (const auto& [name, value] : fields) {
        if (std::ranges::find(parameters, name, &Parameter::name) == parameters.end())
            throw std::invalid_argument("Unexpected argument for " + owner);
    }
    ToolArguments result;
    for (const auto& p : parameters) {
        const auto it = fields.find(p.name);
        const bool missing = it == fields.end() || std::holds_alternative<std::nullptr_t>(it->second);
        if (missing && !p.fallback) throw std::invalid_argument("Missing argument: " + p.name);
        if (missing && std::holds_alternative<std::nullptr_t>(*p.fallback)) continue;
        result.emplace(p.name, normalize_value(p, missing ? *p.fallback : it->second, depth));
    }
    return result;
}

ToolValue normalize_value(const Parameter& p, const ToolValue& value, std::size_t depth) {
    if (depth > max_schema_depth)
        throw std::invalid_argument(p.name + " exceeds maximum nesting depth");
    switch (p.type) {
    case ParameterType::String: {
        const auto* text = std::get_if<std::string>(&value);
        if (!text) throw std::invalid_argument(p.name + " must be a string");
        std::string compact;
        if (p.collapse_spaces) {
            bool space = false;
            for (const char c : *text) {
                if (c == ' ' || c == '\t') {
                    space = !compact.empty();
                    continue;
                }
                if (space) compact += ' ';
                compact += c;
                space = false;
            }
            text = &compact;
        }
        if (!p.allowed_values.empty() && std::ranges::find(p.allowed_values, *text) == p.allowed_values.end())
            throw std::invalid_argument(p.name + " must be one of the allowed values");
        return *text;
    }
    case ParameterType::Integer: {
        const auto* number = std::get_if<std::int64_t>(&value);
        if (!number) throw std::invalid_argument(p.name + " must be an integer");
        if (p.range && (*number < p.range->min || *number > p.range->max))
            throw std::invalid_argument(p.name + " must be between " + std::to_string(p.range->min)
                                        + " and " + std::to_string(p.range->max));
        return *number;
    }
    case ParameterType::Number: {
        double number = 0.0;
        if (const auto* d = std::get_if<double>(&value)) number = *d;
        else if (const auto* i = std::get_if<std::int64_t>(&value)) number = static_cast<double>(*i);
        else throw std::invalid_argument(p.name + " must be a number");
        if (!std::isfinite(number))
            throw std::invalid_argument(p.name + " must be a finite number");
        if (p.number_range && (number < p.number_range->min || number > p.number_range->max))
            throw std::invalid_argument(p.name + " must be between " + std::to_string(p.number_range->min)
                                        + " and " + std::to_string(p.number_range->max));
        return number;
    }
    case ParameterType::Boolean:
        if (!std::holds_alternative<bool>(value))
            throw std::invalid_argument(p.name + " must be a boolean");
        return value;
    case ParameterType::Array: {
        const auto* array = std::get_if<ToolBox<ToolArray>>(&value);
        if (!array || !array->get()) throw std::invalid_argument(p.name + " must be an array");
        if (p.min_items && (*array)->items.size() < *p.min_items)
            throw std::invalid_argument(p.name + " must contain at least " + std::to_string(*p.min_items) + " items");
        if (p.max_items && (*array)->items.size() > *p.max_items)
            throw std::invalid_argument(p.name + " must contain at most " + std::to_string(*p.max_items) + " items");
        if (!p.items) throw std::invalid_argument("Array parameter requires an item schema: " + p.name);
        ToolArray normalized;
        normalized.items.reserve((*array)->items.size());
        for (const auto& item : (*array)->items)
            normalized.items.push_back(normalize_value(*p.items, item, depth + 1));
        return ToolBox<ToolArray>(std::move(normalized));
    }
    case ParameterType::Object: {
        const auto* object = std::get_if<ToolBox<ToolObject>>(&value);
        if (!object || !object->get()) throw std::invalid_argument(p.name + " must be an object");
        return ToolBox<ToolObject>(ToolObject{normalize_fields(p.name, p.properties, (*object)->fields, depth + 1)});
    }
    }
    throw std::invalid_argument("Unsupported parameter type");
}

void validate_parameter(const Parameter& p, const std::string& owner, std::size_t depth);

void validate_fields(const std::vector<Parameter>& fields, const std::string& owner, std::size_t depth) {
    std::set<std::string_view> names;
    for (const auto& field : fields) {
        if (field.name.empty() || !names.insert(field.name).second)
            throw std::invalid_argument("Invalid or duplicate parameter for " + owner);
        validate_parameter(field, owner, depth);
    }
}

void validate_parameter(const Parameter& p, const std::string& owner, std::size_t depth) {
    if (depth > max_schema_depth)
        throw std::invalid_argument("Parameter schema exceeds maximum nesting depth for " + owner);
    if (p.range && (p.type != ParameterType::Integer || p.range->min > p.range->max))
        throw std::invalid_argument("Invalid integer range for " + p.name);
    if (p.number_range && (p.type != ParameterType::Number ||
                           !std::isfinite(p.number_range->min) || !std::isfinite(p.number_range->max) ||
                           p.number_range->min > p.number_range->max))
        throw std::invalid_argument("Invalid number range for " + p.name);
    if (!p.allowed_values.empty()) {
        if (p.type != ParameterType::String)
            throw std::invalid_argument("Allowed values require a string parameter: " + p.name);
        std::set<std::string_view> seen;
        for (const auto& allowed : p.allowed_values) {
            if (allowed.empty() || !seen.insert(allowed).second)
                throw std::invalid_argument("Invalid or duplicate allowed value for " + p.name);
        }
    }
    if ((p.min_items || p.max_items || p.items) && p.type != ParameterType::Array)
        throw std::invalid_argument("Array constraints require an array parameter: " + p.name);
    if (p.type == ParameterType::Array) {
        if (!p.items)
            throw std::invalid_argument("Array parameter requires an item schema: " + p.name);
        if (p.min_items && p.max_items && *p.min_items > *p.max_items)
            throw std::invalid_argument("Invalid array length range for " + p.name);
        validate_parameter(*p.items, p.name, depth + 1);
    }
    if (!p.properties.empty() && p.type != ParameterType::Object)
        throw std::invalid_argument("Object properties require an object parameter: " + p.name);
    if (p.type == ParameterType::Object) validate_fields(p.properties, p.name, depth + 1);
    if (p.fallback && !std::holds_alternative<std::nullptr_t>(*p.fallback))
        static_cast<void>(normalize_value(p, *p.fallback, depth));
}

} // namespace（匿名命名空间）

void ToolRegistry::validate_schema(const ToolSpec& spec) {
    validate_fields(spec.parameters, spec.name, 0);
    if (spec.target == ToolPath::Move) {
        const auto from = std::ranges::find(spec.parameters, "from", &Parameter::name);
        const auto to = std::ranges::find(spec.parameters, "to", &Parameter::name);
        if (spec.access != ToolAccess::Write ||
            from == spec.parameters.end() || from->type != ParameterType::String || from->fallback ||
            to == spec.parameters.end() || to->type != ParameterType::String || to->fallback)
            throw std::invalid_argument("Invalid workspace move target for " + spec.name);
        return;
    }
    if (spec.target != ToolPath::None) {
        const auto path = std::ranges::find(spec.parameters, "path", &Parameter::name);
        if (path == spec.parameters.end() || path->type != ParameterType::String || path->fallback ||
            spec.access == ToolAccess::Execute ||
            (spec.target == ToolPath::Create && spec.access != ToolAccess::Write))
            throw std::invalid_argument("Invalid workspace target for " + spec.name);
    }
}

ToolArguments ToolRegistry::validate(const ToolSpec& spec, const ToolArguments& args) {
    return normalize_fields(spec.name, spec.parameters, args, 0);
}

} // namespace mint（命名空间结束）
