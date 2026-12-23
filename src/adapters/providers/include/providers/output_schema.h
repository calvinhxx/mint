#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace mint {

// Loaded JSON Schema stored as serialized text so nlohmann/json stays private to providers.
// 以序列化文本形式保存已加载的 JSON Schema，避免向公开头文件泄露 nlohmann/json。
struct OutputSchema {
    std::string raw_json;
};

OutputSchema load_output_schema(const std::string& path);
std::optional<std::string> validate_json_output(const OutputSchema& schema, std::string_view answer);
std::string output_schema_instruction(const OutputSchema& schema);

} // namespace mint（命名空间结束）
