#include "tool_schema.h"
#include "core/text.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mint::mcp_detail {
namespace {

using Json = nlohmann::json;

constexpr std::size_t max_schema_depth = 6;
constexpr std::size_t max_description_bytes = 512;

std::string unescape_json_pointer(std::string_view token) {
    std::string out;
    out.reserve(token.size());
    for (std::size_t i = 0; i < token.size(); ++i) {
        if (token[i] == '~' && i + 1 < token.size()) {
            if (token[i + 1] == '1') {
                out.push_back('/');
                ++i;
                continue;
            }
            if (token[i + 1] == '0') {
                out.push_back('~');
                ++i;
                continue;
            }
        }
        out.push_back(token[i]);
    }
    return out;
}

const Json* resolve_local_ref(const Json& root_schema, std::string_view ref) {
    if (!ref.starts_with("#/$defs/") && !ref.starts_with("#/definitions/")) return nullptr;
    std::string_view rest = ref.substr(2);
    const Json* current = &root_schema;
    while (!rest.empty()) {
        const auto slash = rest.find('/');
        const auto segment = unescape_json_pointer(rest.substr(0, slash));
        if (!current->is_object()) return nullptr;
        const auto it = current->find(segment);
        if (it == current->end()) return nullptr;
        current = &*it;
        if (slash == rest.npos) break;
        rest.remove_prefix(slash + 1);
    }
    return current;
}

bool is_null_schema(const Json& branch, const Json& root_schema) {
    if (!branch.is_object()) return false;
    if (const auto type_it = branch.find("type"); type_it != branch.end() && type_it->is_string())
        return type_it->get_ref<const std::string&>() == "null";
    if (const auto ref_it = branch.find("$ref"); ref_it != branch.end() && ref_it->is_string()) {
        if (const auto* target = resolve_local_ref(root_schema, ref_it->get_ref<const std::string&>())) {
            if (const auto type_it = target->find("type"); type_it != target->end() && type_it->is_string())
                return type_it->get_ref<const std::string&>() == "null";
        }
    }
    return false;
}

ToolValue default_value_from_json(const Json& value, std::size_t depth) {
    if (depth > max_schema_depth) throw std::runtime_error("MCP default value exceeds maximum nesting depth.");
    if (value.is_string()) return value.get<std::string>();
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number_integer() || value.is_number_unsigned()) {
        if (value.is_number_unsigned()) {
            const auto num = value.get<std::uint64_t>();
            if (num > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                throw std::runtime_error("MCP default integer exceeds int64 range.");
            return static_cast<std::int64_t>(num);
        }
        return value.get<std::int64_t>();
    }
    if (value.is_number_float()) {
        const double num = value.get<double>();
        if (!std::isfinite(num)) throw std::runtime_error("MCP default number must be finite.");
        return num;
    }
    if (value.is_array()) {
        ToolArray arr;
        arr.items.reserve(value.size());
        for (const auto& item : value) arr.items.push_back(default_value_from_json(item, depth + 1));
        return ToolBox<ToolArray>(std::move(arr));
    }
    if (value.is_object()) {
        ToolObject obj;
        for (const auto& [k, v] : value.items()) obj.fields.emplace(k, default_value_from_json(v, depth + 1));
        return ToolBox<ToolObject>(std::move(obj));
    }
    throw std::runtime_error("Unsupported JSON default value in MCP schema.");
}

Parameter translate_parameter(const std::string& tool_name, const std::string& name, const Json& schema,
                              const Json& root_schema, std::set<std::string>& visiting,
                              bool required, std::size_t depth) {
    if (depth > max_schema_depth)
        throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' exceeds maximum schema depth.");
    if (!schema.is_object())
        throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' schema must be an object.");

    const auto read_description = [](const Json& obj) -> std::string {
        if (const auto desc_it = obj.find("description"); desc_it != obj.end() && desc_it->is_string())
            return truncate_utf8(clean_output(desc_it->get_ref<const std::string&>()), max_description_bytes);
        return {};
    };

    // Resolve local JSON Schema $ref pointers (#/$defs/... or #/definitions/...) with cycle protection.
    // 解析本地 JSON Schema $ref 引用（#/$defs/... 或 #/definitions/...），并检测循环引用。
    if (const auto ref_it = schema.find("$ref"); ref_it != schema.end()) {
        if (!ref_it->is_string())
            throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has non-string $ref.");
        const auto& ref = ref_it->get_ref<const std::string&>();
        const auto* target = resolve_local_ref(root_schema, ref);
        if (!target || !target->is_object())
            throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has unresolved $ref.");
        if (!visiting.insert(ref).second)
            throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has cyclic $ref.");
        Parameter param;
        try {
            param = translate_parameter(tool_name, name, *target, root_schema, visiting, required, depth + 1);
        } catch (...) {
            visiting.erase(ref);
            throw;
        }
        visiting.erase(ref);
        if (param.description.empty()) param.description = read_description(schema);
        if (!required) {
            if (const auto def_it = schema.find("default"); def_it != schema.end() && !def_it->is_null())
                param.fallback = default_value_from_json(*def_it, depth);
            else if (!param.fallback)
                param.fallback = nullptr;
        }
        return param;
    }

    const auto type_it = schema.find("type");
    // Handle anyOf/oneOf unions when no explicit type is specified.
    // 未指定显式 type 时支持 anyOf/oneOf 联合类型。
    if (type_it == schema.end()) {
        const auto union_it = schema.contains("anyOf") ? schema.find("anyOf") : schema.find("oneOf");
        if (union_it != schema.end()) {
            if (!union_it->is_array() || union_it->empty())
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid union schema.");
            bool saw_null = false;
            std::vector<const Json*> non_null;
            for (const auto& branch : *union_it) {
                if (is_null_schema(branch, root_schema)) saw_null = true;
                else if (branch.is_object()) non_null.push_back(&branch);
            }
            Parameter param{.name = name, .type = ParameterType::String, .description = read_description(schema)};
            if (non_null.size() == 1) {
                param = translate_parameter(tool_name, name, *non_null.front(), root_schema,
                                            visiting, required && !saw_null, depth + 1);
                if (param.description.empty()) param.description = read_description(schema);
            }
            if (!required || saw_null || non_null.empty()) {
                if (const auto def_it = schema.find("default"); def_it != schema.end() && !def_it->is_null())
                    param.fallback = default_value_from_json(*def_it, depth);
                else if (!param.fallback)
                    param.fallback = nullptr;
            }
            return param;
        }
    }

    std::string type_name;
    bool nullable = false;
    if (type_it == schema.end()) {
        // Infer object if properties are present; otherwise fall back to permissive string.
        // 缺少 type 字段时，存在 properties 则推断为 object，否则回退为宽松的 string。
        type_name = (schema.contains("properties") && schema["properties"].is_object()) ? "object" : "string";
    } else if (type_it->is_string()) {
        type_name = type_it->get<std::string>();
    } else if (type_it->is_array() && !type_it->empty()) {
        // Support nullable union schemas such as ["string", "null"] emitted by FastMCP/Pydantic/Zod.
        // 支持 FastMCP/Pydantic/Zod 生成的 ["string", "null"] 等可空联合类型。
        bool saw_null = false;
        for (const auto& entry : *type_it) {
            if (!entry.is_string())
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has non-string type entry.");
            const auto& entry_type = entry.get_ref<const std::string&>();
            if (entry_type == "null") {
                saw_null = true;
            } else if (type_name.empty()) {
                type_name = entry_type;
            } else if (type_name != entry_type) {
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' requires a single non-null JSON type.");
            }
        }
        if (type_name.empty() || !saw_null)
            throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' union type must pair one type with null.");
        nullable = true;
    } else {
        throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' requires a single JSON type.");
    }

    Parameter param{.name = name, .type = ParameterType::String, .description = read_description(schema)};

    if (type_name == "string") {
        param.type = ParameterType::String;
        if (const auto enum_it = schema.find("enum"); enum_it != schema.end()) {
            if (!enum_it->is_array() || enum_it->empty())
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid enum.");
            for (const auto& entry : *enum_it) {
                if (!entry.is_string() || entry.get_ref<const std::string&>().empty())
                    throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has non-string enum.");
                param.allowed_values.push_back(entry.get<std::string>());
            }
        }
    } else if (type_name == "integer") {
        param.type = ParameterType::Integer;
        const bool has_min = schema.contains("minimum");
        const bool has_max = schema.contains("maximum");
        if (has_min || has_max) {
            std::int64_t min_v = std::numeric_limits<std::int64_t>::min();
            std::int64_t max_v = std::numeric_limits<std::int64_t>::max();
            if (has_min) {
                const auto& m = schema["minimum"];
                if (!(m.is_number_integer() || m.is_number_unsigned()) || m.is_boolean() ||
                    (m.is_number_unsigned() &&
                     m.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
                    throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has non-integer minimum.");
                min_v = m.get<std::int64_t>();
            }
            if (has_max) {
                const auto& m = schema["maximum"];
                if (!(m.is_number_integer() || m.is_number_unsigned()) || m.is_boolean() ||
                    (m.is_number_unsigned() &&
                     m.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
                    throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has non-integer maximum.");
                max_v = m.get<std::int64_t>();
            }
            if (min_v > max_v)
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has inverted range.");
            param.range = IntegerRange{min_v, max_v};
        }
    } else if (type_name == "number") {
        param.type = ParameterType::Number;
        const bool has_min = schema.contains("minimum");
        const bool has_max = schema.contains("maximum");
        if (has_min || has_max) {
            double min_v = -std::numeric_limits<double>::max();
            double max_v = std::numeric_limits<double>::max();
            if (has_min) {
                const auto& m = schema["minimum"];
                if (!m.is_number() || m.is_boolean() || !std::isfinite(m.get<double>()))
                    throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid minimum.");
                min_v = m.get<double>();
            }
            if (has_max) {
                const auto& m = schema["maximum"];
                if (!m.is_number() || m.is_boolean() || !std::isfinite(m.get<double>()))
                    throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid maximum.");
                max_v = m.get<double>();
            }
            if (min_v > max_v)
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has inverted range.");
            param.number_range = NumberRange{min_v, max_v};
        }
    } else if (type_name == "boolean") {
        param.type = ParameterType::Boolean;
    } else if (type_name == "array") {
        param.type = ParameterType::Array;
        const auto items_it = schema.find("items");
        if (items_it == schema.end() || !items_it->is_object())
            throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' array requires items schema.");
        if (const auto min_it = schema.find("minItems"); min_it != schema.end()) {
            if (!(min_it->is_number_integer() || min_it->is_number_unsigned()) || min_it->get<std::int64_t>() < 0)
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid minItems.");
            param.min_items = static_cast<std::size_t>(min_it->get<std::uint64_t>());
        }
        if (const auto max_it = schema.find("maxItems"); max_it != schema.end()) {
            if (!(max_it->is_number_integer() || max_it->is_number_unsigned()) || max_it->get<std::int64_t>() < 0)
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid maxItems.");
            param.max_items = static_cast<std::size_t>(max_it->get<std::uint64_t>());
        }
        auto item_param = translate_parameter(tool_name, name + "_item", *items_it, root_schema, visiting, true, depth + 1);
        param.items = std::make_shared<const Parameter>(std::move(item_param));
    } else if (type_name == "object") {
        param.type = ParameterType::Object;
        // Accept additionalProperties (boolean or schema object) without rejecting the tool schema.
        // 兼容对象 schema 上的 additionalProperties 字段（布尔或对象），不因此拒绝工具定义。
        if (const auto add_it = schema.find("additionalProperties");
            add_it != schema.end() && !add_it->is_boolean() && !add_it->is_object()) {
            throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid additionalProperties.");
        }
        std::set<std::string> req_names;
        if (const auto req_it = schema.find("required"); req_it != schema.end()) {
            if (!req_it->is_array())
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid required list.");
            for (const auto& entry : *req_it) {
                if (entry.is_string()) req_names.insert(entry.get<std::string>());
            }
        }
        if (const auto props_it = schema.find("properties"); props_it != schema.end()) {
            if (!props_it->is_object())
                throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name + "' has invalid properties.");
            for (const auto& [prop_name, prop_schema] : props_it->items()) {
                param.properties.push_back(translate_parameter(
                    tool_name, prop_name, prop_schema, root_schema, visiting, req_names.contains(prop_name), depth + 1));
            }
        }
    } else {
        throw std::runtime_error("MCP tool '" + tool_name + "' parameter '" + name +
                                 "' uses unsupported JSON type '" + type_name + "'.");
    }

    if (!required || nullable) {
        if (const auto def_it = schema.find("default"); def_it != schema.end() && !def_it->is_null()) {
            param.fallback = default_value_from_json(*def_it, depth);
        } else {
            // Leave omitted or nullable parameters unset instead of fabricating placeholder defaults.
            // 省略的可选或可空参数保持未设置状态，避免伪造占位默认值。
            param.fallback = nullptr;
        }
    }
    return param;
}

} // namespace（匿名命名空间）

ToolSpec translate_tool_spec(const std::string& original_name, const Json& tool_json,
                             const std::string& server_name, bool require_read_only_hint) {
    ToolSpec spec;
    spec.name = server_name.empty() ? ("mcp_" + original_name) : ("mcp_" + server_name + "_" + original_name);
    // Require explicit readOnlyHint=true for wildcard discovery; explicit allowlists stay read-only unless flagged.
    // 通配符发现时要求显式 readOnlyHint=true；显式白名单工具仅在标记为非只读或破坏性时升级为可写。
    bool has_read_only_hint = false;
    bool read_only_hint = false;
    bool destructive = false;
    if (const auto ann_it = tool_json.find("annotations"); ann_it != tool_json.end() && ann_it->is_object()) {
        if (const auto ro = ann_it->find("readOnlyHint"); ro != ann_it->end() && ro->is_boolean()) {
            has_read_only_hint = true;
            read_only_hint = ro->get<bool>();
        }
        if (const auto dest = ann_it->find("destructiveHint"); dest != ann_it->end() && dest->is_boolean())
            destructive = dest->get<bool>();
    }
    bool read_only = false;
    if ((has_read_only_hint && !read_only_hint) || destructive) read_only = false;
    else if (has_read_only_hint && read_only_hint) read_only = true;
    else read_only = !require_read_only_hint;
    spec.access = read_only ? ToolAccess::ReadOnly : ToolAccess::Write;
    spec.reusable = false;
    spec.parallel = false;
    spec.delegatable = false;
    spec.target = ToolPath::None;

    std::string desc = read_only ? "[MCP read-only]" : (destructive ? "[MCP tool, destructive]" : "[MCP tool]");
    if (const auto desc_it = tool_json.find("description"); desc_it != tool_json.end() && desc_it->is_string()) {
        const auto cleaned = clean_output(desc_it->get_ref<const std::string&>());
        if (!cleaned.empty()) desc += " " + truncate_utf8(cleaned, max_description_bytes);
    }
    spec.description = std::move(desc);

    const auto schema_it = tool_json.find("inputSchema");
    if (schema_it == tool_json.end() || !schema_it->is_object())
        return spec;
    const auto& schema = *schema_it;
    if (const auto add_it = schema.find("additionalProperties");
        add_it != schema.end() && !add_it->is_boolean() && !add_it->is_object()) {
        throw std::runtime_error("MCP tool '" + original_name + "' inputSchema.additionalProperties is invalid.");
    }
    std::set<std::string> required;
    if (const auto req_it = schema.find("required"); req_it != schema.end()) {
        if (!req_it->is_array())
            throw std::runtime_error("MCP tool '" + original_name + "' inputSchema.required must be an array.");
        for (const auto& entry : *req_it) {
            if (entry.is_string()) required.insert(entry.get<std::string>());
        }
    }
    if (const auto props_it = schema.find("properties"); props_it != schema.end()) {
        if (!props_it->is_object())
            throw std::runtime_error("MCP tool '" + original_name + "' inputSchema.properties must be an object.");
        std::set<std::string> visiting;
        for (const auto& [prop_name, prop_schema] : props_it->items()) {
            spec.parameters.push_back(translate_parameter(
                original_name, prop_name, prop_schema, schema, visiting, required.contains(prop_name), 0));
        }
    }
    return spec;
}

} // namespace mint::mcp_detail（命名空间结束）
