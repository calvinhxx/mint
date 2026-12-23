#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace mint::lsp_detail {

std::optional<std::pair<std::size_t, std::size_t>> extract_start(const nlohmann::json& range,
                                                                std::string_view doc_text);
std::int64_t lsp_offset(std::string_view text, std::int64_t line, std::int64_t column) noexcept;

// A report belongs to one version of an open document. Empty and pending are distinct.
// 诊断报告绑定到打开文档的某个版本，区分已确认的空报告与尚未收到报告。
struct OpenDocument {
    std::string text;
    std::int64_t version;
    std::uint64_t touched;
    std::optional<std::string> report{};

    void publish(const nlohmann::json& params);
    void record(const nlohmann::json& diagnostics);
    std::string render(std::size_t limit, bool post_edit) const;
};

} // namespace mint::lsp_detail（命名空间结束）
