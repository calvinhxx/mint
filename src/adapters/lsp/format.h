#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mint::lsp_detail {

// Look up text for an open document so UTF-16 columns map back to UTF-8 columns.
// 查找已打开文档的正文，以便将 UTF-16 列号映射回 UTF-8 列号。
using DocLookup = std::function<std::string_view(const std::string& uri, std::string_view rel)>;

struct FormattedSymbols {
    std::string text;
    bool matched = false;
};

std::string percent_encode_path(std::string_view path);
std::optional<std::string> percent_decode(std::string_view encoded);
std::string language_id_for(const std::filesystem::path& path);
std::optional<std::filesystem::path> local_file_path(std::string_view uri,
                                                     const std::filesystem::path& canonical_root);
std::optional<std::string> uri_to_workspace_relative_canonical(std::string_view uri,
                                                               const std::filesystem::path& canonical_root);
std::string symbol_kind_name(int kind) noexcept;
void flatten_document_symbols(const nlohmann::json& items, const std::string& prefix,
                              std::vector<std::string>& lines, bool& truncated);
std::string format_document_symbols(const nlohmann::json& result, std::size_t max_bytes);
FormattedSymbols format_workspace_symbols(const nlohmann::json& result,
                                          const std::filesystem::path& workspace_root,
                                          std::size_t max_bytes, const DocLookup& lookup_doc);
std::string format_locations(const nlohmann::json& result, const std::filesystem::path& workspace_root,
                             std::size_t max_bytes, const DocLookup& lookup_doc);
std::string format_call_hierarchy(const nlohmann::json& result, bool incoming,
                                  const std::filesystem::path& workspace_root,
                                  std::size_t max_bytes, const DocLookup& lookup_doc);
std::string format_hover(const nlohmann::json& result, std::size_t max_bytes);

} // namespace mint::lsp_detail（命名空间结束）
