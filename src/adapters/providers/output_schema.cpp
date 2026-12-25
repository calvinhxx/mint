#include "providers/output_schema.h"
#include "core/text.h"
#include "platform/publication.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace mint {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr std::uintmax_t max_schema_bytes = 64 * 1024;
constexpr std::size_t max_schema_depth = 16;

bool is_valid_type_name(std::string_view name) noexcept {
    return name == "object" || name == "array" || name == "string" || name == "integer" ||
           name == "number" || name == "boolean" || name == "null";
}

bool is_json_number(const Json& value) noexcept {
    return value.is_number() && !value.is_boolean();
}

bool is_json_integer(const Json& value) noexcept {
    return (value.is_number_integer() || value.is_number_unsigned()) && !value.is_boolean();
}

std::size_t utf8_codepoints(std::string_view text) noexcept {
    std::size_t count = 0;
    for (const char raw : text) {
        const auto byte = static_cast<unsigned char>(raw);
        if ((byte & 0xc0u) != 0x80u) ++count;
    }
    return count;
}

std::string json_type_name(const Json& value) {
    if (value.is_null()) return "null";
    if (value.is_boolean()) return "boolean";
    if (value.is_array()) return "array";
    if (value.is_object()) return "object";
    if (value.is_string()) return "string";
    if (is_json_integer(value)) return "integer";
    if (value.is_number()) return "number";
    return "unknown";
}

bool matches_single_type(const Json& value, std::string_view type) noexcept {
    if (type == "null") return value.is_null();
    if (type == "boolean") return value.is_boolean();
    if (type == "string") return value.is_string();
    if (type == "array") return value.is_array();
    if (type == "object") return value.is_object();
    if (type == "integer") return is_json_integer(value);
    if (type == "number") return is_json_number(value);
    return false;
}

bool int_equals_double(std::int64_t i, double d) noexcept {
    if (!std::isfinite(d) || d != std::trunc(d)) return false;
    // Both ±2^63 are exact in IEEE 754 double, so this prevents out-of-range casts.
    // ±2^63 在 IEEE 754 double 中均可精确表示，可避免越界转换。
    if (d < -9223372036854775808.0 || d >= 9223372036854775808.0) return false;
    return static_cast<std::int64_t>(d) == i;
}

bool uint_equals_double(std::uint64_t u, double d) noexcept {
    if (!std::isfinite(d) || d != std::trunc(d)) return false;
    if (d < 0.0 || d >= 18446744073709551616.0) return false;
    return static_cast<std::uint64_t>(d) == u;
}

bool json_equal(const Json& a, const Json& b) noexcept {
    if (a.is_boolean() != b.is_boolean()) return false;
    if (a.is_null() && b.is_null()) return true;
    if (a.is_boolean()) return a.get<bool>() == b.get<bool>();
    if (a.is_string() && b.is_string()) return a.get_ref<const std::string&>() == b.get_ref<const std::string&>();
    if (is_json_number(a) && is_json_number(b)) {
        if (is_json_integer(a) && is_json_integer(b)) {
            if (a.is_number_unsigned() && b.is_number_unsigned())
                return a.get<std::uint64_t>() == b.get<std::uint64_t>();
            if (!a.is_number_unsigned() && !b.is_number_unsigned())
                return a.get<std::int64_t>() == b.get<std::int64_t>();
            if (a.is_number_unsigned()) {
                const auto bv = b.get<std::int64_t>();
                return bv >= 0 && a.get<std::uint64_t>() == static_cast<std::uint64_t>(bv);
            }
            const auto av = a.get<std::int64_t>();
            return av >= 0 && static_cast<std::uint64_t>(av) == b.get<std::uint64_t>();
        }
        if (is_json_integer(a)) {
            return a.is_number_unsigned() ? uint_equals_double(a.get<std::uint64_t>(), b.get<double>())
                                          : int_equals_double(a.get<std::int64_t>(), b.get<double>());
        }
        if (is_json_integer(b)) {
            return b.is_number_unsigned() ? uint_equals_double(b.get<std::uint64_t>(), a.get<double>())
                                          : int_equals_double(b.get<std::int64_t>(), a.get<double>());
        }
        return a.get<double>() == b.get<double>();
    }
    if (a.is_array() && b.is_array()) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (!json_equal(a[i], b[i])) return false;
        }
        return true;
    }
    if (a.is_object() && b.is_object()) {
        if (a.size() != b.size()) return false;
        for (const auto& [k, v] : a.items()) {
            const auto it = b.find(k);
            if (it == b.end() || !json_equal(v, *it)) return false;
        }
        return true;
    }
    return false;
}

void validate_schema_node(const Json& schema, const std::string& path, std::size_t depth) {
    if (depth > max_schema_depth)
        throw std::runtime_error("Output schema exceeds maximum nesting depth at " + path + ".");
    if (!schema.is_object())
        throw std::runtime_error("Output schema node must be a JSON object at " + path + ".");

    if (const auto it = schema.find("type"); it != schema.end()) {
        if (it->is_string()) {
            if (!is_valid_type_name(it->get_ref<const std::string&>()))
                throw std::runtime_error("Invalid schema type at " + path + ".");
        } else if (it->is_array() && !it->empty()) {
            for (const auto& item : *it) {
                if (!item.is_string() || !is_valid_type_name(item.get_ref<const std::string&>()))
                    throw std::runtime_error("Invalid schema type entry at " + path + ".");
            }
        } else {
            throw std::runtime_error("Schema 'type' must be a valid type string or non-empty array at " + path + ".");
        }
    }

    if (const auto it = schema.find("properties"); it != schema.end()) {
        if (!it->is_object())
            throw std::runtime_error("Schema 'properties' must be an object at " + path + ".");
        for (const auto& [name, subschema] : it->items())
            validate_schema_node(subschema, path + ".properties." + name, depth + 1);
    }

    if (const auto it = schema.find("required"); it != schema.end()) {
        if (!it->is_array())
            throw std::runtime_error("Schema 'required' must be an array of strings at " + path + ".");
        for (const auto& item : *it) {
            if (!item.is_string())
                throw std::runtime_error("Schema 'required' entries must be strings at " + path + ".");
        }
    }

    if (const auto it = schema.find("additionalProperties"); it != schema.end()) {
        if (!it->is_boolean() && !it->is_object())
            throw std::runtime_error("Schema 'additionalProperties' must be a boolean or object at " + path + ".");
        if (it->is_object())
            validate_schema_node(*it, path + ".additionalProperties", depth + 1);
    }

    if (const auto it = schema.find("items"); it != schema.end()) {
        if (!it->is_object())
            throw std::runtime_error("Schema 'items' must be a schema object at " + path + ".");
        validate_schema_node(*it, path + ".items", depth + 1);
    }

    if (const auto it = schema.find("enum"); it != schema.end()) {
        if (!it->is_array() || it->empty())
            throw std::runtime_error("Schema 'enum' must be a non-empty array at " + path + ".");
    }

    for (const char* key : {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum"}) {
        if (const auto it = schema.find(key); it != schema.end() && !is_json_number(*it))
            throw std::runtime_error(std::string("Schema '") + key + "' must be a number at " + path + ".");
    }

    for (const char* key : {"minLength", "maxLength", "minItems", "maxItems"}) {
        if (const auto it = schema.find(key); it != schema.end()) {
            if (!is_json_integer(*it) || (!it->is_number_unsigned() && it->get<std::int64_t>() < 0))
                throw std::runtime_error(std::string("Schema '") + key + "' must be a non-negative integer at " + path + ".");
        }
    }

    // Reject unsupported validation keywords instead of silently passing invalid outputs.
    // 拒绝不支持的校验关键字，避免静默放行非法输出。
    for (const char* key : {"$ref", "$defs", "definitions", "anyOf", "oneOf", "allOf", "not",
                            "if", "then", "else", "pattern", "format", "multipleOf",
                            "uniqueItems", "patternProperties", "dependentRequired", "dependentSchemas"}) {
        if (schema.contains(key))
            throw std::runtime_error(std::string("Unsupported output schema keyword '") + key + "' at " + path + ".");
    }
}

std::optional<std::string> validate_value(const Json& schema, const Json& value,
                                          const std::string& path, std::size_t depth) {
    if (depth > max_schema_depth)
        return path + ": value exceeds maximum validation depth.";

    if (const auto it = schema.find("type"); it != schema.end()) {
        bool matched = false;
        if (it->is_string()) {
            matched = matches_single_type(value, it->get_ref<const std::string&>());
        } else if (it->is_array()) {
            for (const auto& entry : *it) {
                if (matches_single_type(value, entry.get_ref<const std::string&>())) {
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) return path + ": expected type " + it->dump() + ", got " + json_type_name(value) + ".";
    }

    if (const auto it = schema.find("const"); it != schema.end()) {
        if (!json_equal(value, *it))
            return path + ": value does not match required constant.";
    }

    if (const auto it = schema.find("enum"); it != schema.end()) {
        bool found = false;
        for (const auto& option : *it) {
            if (json_equal(value, option)) {
                found = true;
                break;
            }
        }
        if (!found) return path + ": value is not in allowed enum set.";
    }

    if (value.is_string()) {
        const auto len = utf8_codepoints(value.get_ref<const std::string&>());
        if (const auto it = schema.find("minLength"); it != schema.end()) {
            const auto min_len = it->get<std::uint64_t>();
            if (len < min_len) return path + ": string shorter than minLength " + std::to_string(min_len) + ".";
        }
        if (const auto it = schema.find("maxLength"); it != schema.end()) {
            const auto max_len = it->get<std::uint64_t>();
            if (len > max_len) return path + ": string longer than maxLength " + std::to_string(max_len) + ".";
        }
    }

    if (is_json_number(value)) {
        const double num = value.get<double>();
        if (const auto it = schema.find("minimum"); it != schema.end() && num < it->get<double>())
            return path + ": number is below minimum " + it->dump() + ".";
        if (const auto it = schema.find("maximum"); it != schema.end() && num > it->get<double>())
            return path + ": number exceeds maximum " + it->dump() + ".";
        if (const auto it = schema.find("exclusiveMinimum"); it != schema.end() && num <= it->get<double>())
            return path + ": number must be greater than " + it->dump() + ".";
        if (const auto it = schema.find("exclusiveMaximum"); it != schema.end() && num >= it->get<double>())
            return path + ": number must be less than " + it->dump() + ".";
    }

    if (value.is_array()) {
        if (const auto it = schema.find("minItems"); it != schema.end()) {
            const auto min_items = it->get<std::uint64_t>();
            if (value.size() < min_items)
                return path + ": array has fewer than " + std::to_string(min_items) + " items.";
        }
        if (const auto it = schema.find("maxItems"); it != schema.end()) {
            const auto max_items = it->get<std::uint64_t>();
            if (value.size() > max_items)
                return path + ": array exceeds " + std::to_string(max_items) + " items.";
        }
        if (const auto it = schema.find("items"); it != schema.end()) {
            for (std::size_t i = 0; i < value.size(); ++i) {
                if (const auto err = validate_value(*it, value[i], path + "[" + std::to_string(i) + "]", depth + 1))
                    return err;
            }
        }
    }

    if (value.is_object()) {
        if (const auto it = schema.find("required"); it != schema.end()) {
            for (const auto& req : *it) {
                const auto& key = req.get_ref<const std::string&>();
                if (!value.contains(key))
                    return path + ": missing required property '" + key + "'.";
            }
        }
        const auto props_it = schema.find("properties");
        const auto add_it = schema.find("additionalProperties");
        for (const auto& [key, field] : value.items()) {
            const std::string child_path = path + "." + key;
            if (props_it != schema.end() && props_it->contains(key)) {
                if (const auto err = validate_value((*props_it)[key], field, child_path, depth + 1))
                    return err;
                continue;
            }
            if (add_it != schema.end()) {
                if (add_it->is_boolean() && !add_it->get<bool>())
                    return path + ": unexpected property '" + key + "'.";
                if (add_it->is_object()) {
                    if (const auto err = validate_value(*add_it, field, child_path, depth + 1))
                        return err;
                }
            }
        }
    }

    return std::nullopt;
}

} // namespace（匿名命名空间）

OutputSchema load_output_schema(const std::string& path) {
    if (path.empty() || !is_text(path) || unsafe_display(path))
        throw std::runtime_error("Invalid --output-schema file path.");
    const fs::path file(std::u8string(path.begin(), path.end()));
    const auto read = platform::read_regular_file(file, static_cast<std::size_t>(max_schema_bytes));
    switch (read.status) {
    case platform::ReadFileStatus::Ok: break;
    case platform::ReadFileStatus::NotFound:
        throw std::runtime_error("Output schema file not found.");
    case platform::ReadFileStatus::NotRegular:
        throw std::runtime_error("Output schema path must be a regular file without symbolic links.");
    case platform::ReadFileStatus::TooLarge:
        throw std::runtime_error("Output schema file must be between 1 and 65536 bytes.");
    case platform::ReadFileStatus::Failed:
        throw std::runtime_error("Cannot read output schema file.");
    }
    if (read.content.empty())
        throw std::runtime_error("Output schema file must be between 1 and 65536 bytes.");
    const auto& content = read.content;
    if (!is_text(content))
        throw std::runtime_error("Output schema file must be valid UTF-8 JSON.");

    const auto parsed = Json::parse(content, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        throw std::runtime_error("Output schema must be a valid JSON object.");
    validate_schema_node(parsed, "$", 0);
    return OutputSchema{parsed.dump()};
}

std::optional<std::string> validate_json_output(const OutputSchema& schema, std::string_view answer) {
    const auto parsed_schema = Json::parse(schema.raw_json, nullptr, false);
    if (parsed_schema.is_discarded() || !parsed_schema.is_object())
        return std::string("Loaded output schema is invalid.");
    try {
        validate_schema_node(parsed_schema, "$", 0);
    } catch (const std::runtime_error& error) {
        return std::string(error.what());
    }
    const auto parsed = Json::parse(answer.begin(), answer.end(), nullptr, false);
    if (parsed.is_discarded())
        return std::string("Response is not valid JSON.");
    return validate_value(parsed_schema, parsed, "$", 0);
}

std::string output_schema_instruction(const OutputSchema& schema) {
    return "Output format requirement: respond ONLY with a single raw JSON value that strictly "
           "matches the following JSON Schema. Do not wrap it in Markdown code fences or add "
           "any explanation before or after the JSON.\n" + schema.raw_json;
}

} // namespace mint（命名空间结束）
