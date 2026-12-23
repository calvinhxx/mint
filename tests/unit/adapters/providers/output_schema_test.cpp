#include "providers/output_schema.h"
#include "support/check.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <filesystem>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {
using mint::test::check;
using mint::test::write_file;

void rejects_load(const fs::path& path, const char* message) {
    try {
        static_cast<void>(mint::load_output_schema(path.string()));
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::logic_error(message);
}

} // namespace（匿名命名空间）

int main() {
    const mint::test::TempDir dir("schema");
    const auto schema_path = dir.path / "schema.json";
    write_file(schema_path, R"({
        "type": "object",
        "required": ["ok", "score", "status", "items"],
        "additionalProperties": false,
        "properties": {
            "ok": {"type": "boolean"},
            "score": {"type": "integer", "minimum": 0, "maximum": 100},
            "status": {"type": "string", "enum": ["pass", "fail"]},
            "note": {"type": ["string", "null"], "minLength": 2, "maxLength": 4},
            "tag": {"const": "v1"},
            "items": {
                "type": "array",
                "minItems": 1,
                "maxItems": 2,
                "items": {
                    "type": "object",
                    "required": ["name"],
                    "properties": {"name": {"type": "string"}},
                    "additionalProperties": {"type": "integer"}
                }
            }
        }
    })");

    const auto schema = mint::load_output_schema(schema_path.string());
    check(!mint::output_schema_instruction(schema).empty(), "Missing schema instruction");

    const std::string valid = R"({"ok":true,"score":42,"status":"pass","note":"测试","tag":"v1","items":[{"name":"a","extra":1}]})";
    check(!mint::validate_json_output(schema, valid), "Valid JSON was rejected");

    const std::string valid_null = R"({"ok":false,"score":0,"status":"fail","note":null,"items":[{"name":"b"}]})";
    check(!mint::validate_json_output(schema, valid_null), "Union null value was rejected");

    check(mint::validate_json_output(schema, "```json\n" + valid + "\n```").has_value(),
           "Markdown-fenced JSON should fail validation");
    check(mint::validate_json_output(schema, "not json").has_value(),
           "Invalid JSON should fail validation");
    check(mint::validate_json_output(schema, R"({"ok":true,"score":42.5,"status":"pass","items":[{"name":"a"}]})").has_value(),
           "Float should not match integer schema");
    check(mint::validate_json_output(schema, R"({"ok":true,"score":101,"status":"pass","items":[{"name":"a"}]})").has_value(),
           "Out-of-range integer should fail");
    check(mint::validate_json_output(schema, R"({"ok":true,"score":1,"status":"other","items":[{"name":"a"}]})").has_value(),
           "Invalid enum should fail");
    check(mint::validate_json_output(schema, R"({"ok":true,"score":1,"status":"pass","note":"a","items":[{"name":"a"}]})").has_value(),
           "Short string should fail minLength");
    check(mint::validate_json_output(schema, R"({"ok":true,"score":1,"status":"pass","tag":"v2","items":[{"name":"a"}]})").has_value(),
           "Mismatched const should fail");
    check(mint::validate_json_output(schema, R"({"ok":true,"score":1,"status":"pass","extra":1,"items":[{"name":"a"}]})").has_value(),
           "Unexpected property should fail additionalProperties:false");
    check(mint::validate_json_output(schema, R"({"ok":true,"score":1,"status":"pass","items":[{"name":"a","extra":"no"}]})").has_value(),
           "Unexpected nested property type should fail additionalProperties schema");
    check(mint::validate_json_output(schema, R"({"ok":true,"score":1,"status":"pass","items":[]})").has_value(),
           "Empty array should fail minItems");

    rejects_load(dir.path / "missing.json", "Missing schema should fail");
    const auto bad_type = dir.path / "bad_type.json";
    write_file(bad_type, R"({"type":"bogus"})");
    rejects_load(bad_type, "Invalid schema type should fail");

    const auto array_root = dir.path / "array.json";
    write_file(array_root, "[]");
    rejects_load(array_root, "Non-object schema root should fail");

    const auto too_big = dir.path / "big.json";
    write_file(too_big, std::string(65537, ' '));
    rejects_load(too_big, "Oversized schema file should fail");

    const auto link = dir.path / "link.json";
    std::error_code ec;
    fs::create_symlink(schema_path, link, ec);
    if (!ec) rejects_load(link, "Symlink schema path should fail");

    // Reject unsupported schema keywords instead of silently passing invalid outputs.
    // 拒绝不支持的 schema 关键字，避免静默放行非法输出。
    for (const char* unsupported : {
             R"({"$ref":"#/$defs/item"})",
             R"({"anyOf":[{"type":"string"},{"type":"integer"}]})",
             R"({"type":"string","pattern":"^[a-z]+$"})",
         }) {
        const auto path = dir.path / "unsupported.json";
        write_file(path, unsupported);
        rejects_load(path, "Unsupported schema keyword should fail");
    }

    // Large integer const comparisons must not lose precision through double conversion.
    // 大整数 const 比较不能因转换为 double 而丢失精度。
    const auto big_int = dir.path / "big_int.json";
    write_file(big_int, R"({"type":"object","required":["n"],"properties":{"n":{"const":9007199254740993}}})");
    const auto big_schema = mint::load_output_schema(big_int.string());
    check(mint::validate_json_output(big_schema, R"({"n":9007199254740992.0})").has_value(),
          "Rounded double must not equal 64-bit integer const");
    check(!mint::validate_json_output(big_schema, R"({"n":9007199254740993})").has_value(),
          "Exact 64-bit integer const should match");
}
