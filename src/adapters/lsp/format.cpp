#include "format.h"
#include "document.h"
#include "core/text.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>

namespace mint::lsp_detail {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr std::size_t max_document_symbols = 100;
constexpr std::size_t max_locations = 50;

bool is_control_byte(unsigned char byte) noexcept {
    return byte < 0x20u || byte == 0x7fu;
}

int hex_digit(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

} // namespace（匿名命名空间）

std::string percent_encode_path(std::string_view path) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size());
    for (const char raw : path) {
        const auto ch = static_cast<unsigned char>(raw);
        const bool unreserved = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                                (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
                                ch == '_' || ch == '~' || ch == '/' || ch == ':';
        if (unreserved) {
            out.push_back(raw);
        } else {
            out.push_back('%');
            out.push_back(hex[(ch >> 4) & 0x0fu]);
            out.push_back(hex[ch & 0x0fu]);
        }
    }
    return out;
}

std::optional<std::string> percent_decode(std::string_view encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '%') {
            if (i + 2 >= encoded.size()) return std::nullopt;
            const int hi = hex_digit(encoded[i + 1]);
            const int lo = hex_digit(encoded[i + 2]);
            if (hi < 0 || lo < 0) return std::nullopt;
            const auto byte = static_cast<unsigned char>((hi << 4) | lo);
            if (is_control_byte(byte)) return std::nullopt;
            out.push_back(static_cast<char>(byte));
            i += 2;
        } else {
            if (is_control_byte(static_cast<unsigned char>(encoded[i]))) return std::nullopt;
            out.push_back(encoded[i]);
        }
    }
    return out;
}

std::string language_id_for(const fs::path& path) {
    const auto suffix = path.extension().u8string();
    std::string ext(suffix.begin(), suffix.end());
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".hpp" || ext == ".hh" ||
        ext == ".hxx" || ext == ".h") return "cpp";
    if (ext == ".c") return "c";
    if (ext == ".py") return "python";
    if (ext == ".tsx") return "typescriptreact";
    if (ext == ".ts") return "typescript";
    if (ext == ".jsx") return "javascriptreact";
    if (ext == ".js" || ext == ".mjs") return "javascript";
    if (ext == ".rs") return "rust";
    if (ext == ".go") return "go";
    if (ext == ".json") return "json";
    return "plaintext";
}

std::optional<fs::path> local_file_path(std::string_view uri, const fs::path& canonical_root) {
    constexpr std::string_view scheme = "file://";
    if (!uri.starts_with(scheme)) return std::nullopt;
    auto rest = uri.substr(scheme.size());
    if (rest.starts_with("localhost/")) rest.remove_prefix(9);
    if (!rest.starts_with('/')) return std::nullopt;
    if (const auto cut = rest.find_first_of("?#"); cut != rest.npos) rest = rest.substr(0, cut);
    const auto decoded = percent_decode(rest);
    if (!decoded || decoded->empty() || !is_text(*decoded)) return std::nullopt;

    // Match drive letters even when the server changes case or encodes the colon.
    // 即使服务器改变盘符大小写或编码冒号，也要将其映射到相同的本地盘。
    std::u8string path(decoded->begin(), decoded->end());
    if constexpr (fs::path::preferred_separator == '\\') {
        const auto drive = canonical_root.root_name().u8string();
        if (drive.size() != 2 || path.size() < 4 || path[2] != ':' || path[3] != '/' ||
            std::tolower(path[1]) != std::tolower(drive[0]) || path.find_first_of(u8"\\:", 3) != path.npos)
            return std::nullopt;
        path.erase(path.begin());
        path[0] = drive[0];
    }
    fs::path candidate(path);
    if (!candidate.is_absolute()) return std::nullopt;
    return candidate.lexically_normal();
}

std::optional<std::string> uri_to_workspace_relative_canonical(std::string_view uri, const fs::path& canonical_root) {
    auto candidate = local_file_path(uri, canonical_root);
    if (!candidate) return std::nullopt;
    std::error_code ec;
    if (fs::exists(*candidate, ec)) {
        const auto resolved = fs::canonical(*candidate, ec);
        if (ec) return std::nullopt;
        candidate = resolved;
    }

    const auto rel = candidate->lexically_relative(canonical_root);
    if (rel.empty() || rel.has_root_path()) return std::nullopt;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") continue;
        if (part.native().front() == '.' || part.has_root_path()) return std::nullopt;
    }
    const auto u8 = rel.generic_u8string();
    std::string out(u8.begin(), u8.end());
    if (!is_text(out) || unsafe_display(out)) return std::nullopt;
    return out;
}

std::string symbol_kind_name(int kind) noexcept {
    switch (kind) {
    case 1: return "file";
    case 2: return "module";
    case 3: return "namespace";
    case 4: return "package";
    case 5: return "class";
    case 6: return "method";
    case 7: return "property";
    case 8: return "field";
    case 9: return "constructor";
    case 10: return "enum";
    case 11: return "interface";
    case 12: return "function";
    case 13: return "variable";
    case 14: return "constant";
    case 22: return "enum_member";
    case 23: return "struct";
    default: return "symbol";
    }
}

void flatten_document_symbols(const Json& items, const std::string& prefix,
                              std::vector<std::string>& lines, bool& truncated) {
    if (!items.is_array()) return;
    for (const auto& sym : items) {
        if (lines.size() >= max_document_symbols) {
            truncated = true;
            return;
        }
        if (!sym.is_object() || !sym.contains("name") || !sym["name"].is_string()) continue;
        const auto name = clean_output(sym["name"].get_ref<const std::string&>());
        const int kind = sym.contains("kind") && sym["kind"].is_number_integer() ? sym["kind"].get<int>() : 0;
        std::size_t line = 0;
        if (sym.contains("selectionRange") && sym["selectionRange"].is_object() &&
            sym["selectionRange"].contains("start") && sym["selectionRange"]["start"].is_object() &&
            sym["selectionRange"]["start"].contains("line") &&
            sym["selectionRange"]["start"]["line"].is_number_integer()) {
            line = static_cast<std::size_t>(sym["selectionRange"]["start"]["line"].get<std::int64_t>() + 1);
        } else if (sym.contains("location") && sym["location"].is_object() &&
                   sym["location"].contains("range") && sym["location"]["range"].is_object() &&
                   sym["location"]["range"].contains("start") &&
                   sym["location"]["range"]["start"].is_object() &&
                   sym["location"]["range"]["start"].contains("line") &&
                   sym["location"]["range"]["start"]["line"].is_number_integer()) {
            const auto raw_line = sym["location"]["range"]["start"]["line"].get<std::int64_t>();
            line = static_cast<std::size_t>(std::max<std::int64_t>(0, raw_line) + 1);
        }
        const std::string full_name = prefix.empty() ? name : prefix + "::" + name;
        lines.push_back(std::to_string(line) + ": [" + symbol_kind_name(kind) + "] " + full_name);
        if (const auto children = sym.find("children"); children != sym.end() && children->is_array())
            flatten_document_symbols(*children, full_name, lines, truncated);
    }
}

std::string format_document_symbols(const Json& result, std::size_t max_bytes) {
    std::vector<std::string> lines;
    bool truncated = false;
    flatten_document_symbols(result, {}, lines, truncated);
    if (lines.empty()) return std::string("No symbols found.\n");
    std::string out;
    for (const auto& line : lines) out += line + '\n';
    if (truncated) out += "[symbols truncated]\n";
    return truncate_utf8(clean_output(out), max_bytes, "\n[output truncated]");
}

FormattedSymbols format_workspace_symbols(const Json& result, const fs::path& workspace_root,
                                          std::size_t max_bytes, const DocLookup& lookup_doc) {
    if (!result.is_array() || result.empty()) return {"No workspace symbols found.\n"};
    std::string out;
    std::size_t count = 0;
    std::size_t omitted = 0;
    bool truncated = false;
    for (const auto& sym : result) {
        if (!sym.is_object() || !sym.contains("location") || !sym["location"].is_object()) continue;
        const auto& loc = sym["location"];
        if (!loc.contains("uri") || !loc["uri"].is_string()) continue;
        const auto uri = loc["uri"].get<std::string>();
        const auto rel = uri_to_workspace_relative_canonical(uri, workspace_root);
        if (!rel) {
            ++omitted;
            continue;
        }
        if (count >= max_locations) {
            truncated = true;
            break;
        }
        const auto name = sym.contains("name") && sym["name"].is_string()
                              ? clean_output(sym["name"].get_ref<const std::string&>())
                              : std::string("symbol");
        const int kind = sym.contains("kind") && sym["kind"].is_number_integer()
                             ? sym["kind"].get<int>()
                             : 0;
        const auto pos = loc.contains("range") ? extract_start(loc["range"], lookup_doc(uri, *rel)) : std::nullopt;
        out += *rel;
        if (pos) out += ":" + std::to_string(pos->first) + ":" + std::to_string(pos->second);
        out += "  [" + symbol_kind_name(kind) + "] " + name + "\n";
        ++count;
    }
    if (out.empty()) return {omitted ? "No workspace symbols found (" + std::to_string(omitted) + " external omitted).\n"
                                     : "No workspace symbols found.\n"};
    if (omitted > 0) out += "(" + std::to_string(omitted) + " external symbol(s) omitted)\n";
    if (truncated) out += "[symbols truncated]\n";
    return {truncate_utf8(clean_output(out), max_bytes, "\n[output truncated]"), true};
}

std::string format_locations(const Json& result, const fs::path& workspace_root, std::size_t max_bytes,
                             const DocLookup& lookup_doc) {
    Json list = Json::array();
    if (result.is_object()) list.push_back(result);
    else if (result.is_array()) list = result;
    else return "No locations found.\n";

    std::vector<std::string> lines;
    std::size_t omitted_external = 0;
    bool truncated = false;
    for (const auto& entry : list) {
        if (!entry.is_object()) continue;
        std::string uri;
        Json range;
        if (entry.contains("targetUri") && entry["targetUri"].is_string()) {
            uri = entry["targetUri"].get<std::string>();
            if (entry.contains("targetSelectionRange")) range = entry["targetSelectionRange"];
            else if (entry.contains("targetRange")) range = entry["targetRange"];
        } else if (entry.contains("uri") && entry["uri"].is_string()) {
            uri = entry["uri"].get<std::string>();
            if (entry.contains("range")) range = entry["range"];
        } else {
            continue;
        }
        const auto rel = uri_to_workspace_relative_canonical(uri, workspace_root);
        if (!rel) {
            ++omitted_external;
            continue;
        }
        if (lines.size() >= max_locations) {
            truncated = true;
            break;
        }
        if (const auto pos = extract_start(range, lookup_doc(uri, *rel))) {
            lines.push_back(*rel + ":" + std::to_string(pos->first) + ":" + std::to_string(pos->second));
        } else {
            lines.push_back(*rel);
        }
    }
    if (lines.empty()) {
        if (omitted_external > 0)
            return "No workspace locations found (" + std::to_string(omitted_external) +
                   " external location(s) omitted).\n";
        return "No locations found.\n";
    }
    std::string out;
    for (const auto& line : lines) out += line + '\n';
    if (omitted_external > 0)
        out += "(" + std::to_string(omitted_external) + " external location(s) omitted)\n";
    if (truncated) out += "[locations truncated]\n";
    return truncate_utf8(clean_output(out), max_bytes, "\n[output truncated]");
}

std::string format_call_hierarchy(const Json& result, bool incoming, const fs::path& workspace_root,
                                  std::size_t max_bytes, const DocLookup& lookup_doc) {
    const std::string_view empty_msg = incoming ? "No incoming calls found.\n" : "No outgoing calls found.\n";
    if (!result.is_array() || result.empty()) return std::string(empty_msg);
    const char* field = incoming ? "from" : "to";
    std::vector<std::string> lines;
    std::size_t omitted_external = 0;
    bool truncated = false;
    for (const auto& entry : result) {
        if (!entry.is_object() || !entry.contains(field) || !entry[field].is_object()) continue;
        const auto& item = entry[field];
        if (!item.contains("uri") || !item["uri"].is_string()) continue;
        const auto uri = item["uri"].get<std::string>();
        const auto rel = uri_to_workspace_relative_canonical(uri, workspace_root);
        if (!rel) {
            ++omitted_external;
            continue;
        }
        if (lines.size() >= max_locations) {
            truncated = true;
            break;
        }
        const auto name = item.contains("name") && item["name"].is_string()
                              ? clean_output(item["name"].get_ref<const std::string&>())
                              : std::string("symbol");
        const int kind = item.contains("kind") && item["kind"].is_number_integer() ? item["kind"].get<int>() : 0;
        Json range;
        if (item.contains("selectionRange") && item["selectionRange"].is_object()) range = item["selectionRange"];
        else if (item.contains("range") && item["range"].is_object()) range = item["range"];
        std::string line = *rel;
        if (const auto pos = extract_start(range, lookup_doc(uri, *rel)))
            line += ":" + std::to_string(pos->first) + ":" + std::to_string(pos->second);
        line += "  [" + symbol_kind_name(kind) + "] " + name;
        lines.push_back(std::move(line));
    }
    if (lines.empty()) {
        if (omitted_external > 0)
            return std::string(incoming ? "No workspace incoming calls found (" : "No workspace outgoing calls found (") +
                   std::to_string(omitted_external) + " external omitted).\n";
        return std::string(empty_msg);
    }
    std::string out;
    for (const auto& line : lines) out += line + '\n';
    if (omitted_external > 0)
        out += "(" + std::to_string(omitted_external) + " external call(s) omitted)\n";
    if (truncated) out += "[calls truncated]\n";
    return truncate_utf8(clean_output(out), max_bytes, "\n[output truncated]");
}

std::string format_hover(const Json& result, std::size_t max_bytes) {
    if (!result.is_object() || !result.contains("contents")) return "No hover information.\n";
    const auto& contents = result["contents"];
    std::string out;
    if (contents.is_string()) {
        out = contents.get<std::string>();
    } else if (contents.is_object() && contents.contains("value") && contents["value"].is_string()) {
        out = contents["value"].get<std::string>();
    } else if (contents.is_array()) {
        for (const auto& item : contents) {
            if (!out.empty()) out.push_back('\n');
            if (item.is_string()) out += item.get<std::string>();
            else if (item.is_object() && item.contains("value") && item["value"].is_string())
                out += item["value"].get<std::string>();
        }
    }
    if (out.empty()) return "No hover information.\n";
    return truncate_utf8(clean_output(out), max_bytes, "\n[output truncated]");
}

} // namespace mint::lsp_detail（命名空间结束）
