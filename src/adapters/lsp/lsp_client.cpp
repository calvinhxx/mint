#include "lsp/lsp_client.h"
#include "channel.h"
#include "document.h"
#include "core/cancellation.h"
#include "core/text.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace mint {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using lsp_detail::extract_start;

constexpr std::size_t max_open_file_bytes = 4 * 1024 * 1024;
constexpr std::size_t max_document_symbols = 100;
constexpr std::size_t max_locations = 50;
constexpr std::size_t max_open_docs = 64;

bool is_control_byte(unsigned char byte) noexcept {
    return byte < 0x20u || byte == 0x7fu;
}

int hex_digit(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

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
    std::string ext = path.extension().string();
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

std::optional<std::string> uri_to_workspace_relative_canonical(std::string_view uri, const fs::path& canonical_root) {
    constexpr std::string_view scheme = "file://";
    if (!uri.starts_with(scheme)) return std::nullopt;
    auto rest = uri.substr(scheme.size());
    if (rest.starts_with("localhost/")) rest.remove_prefix(9);
    if (!rest.starts_with('/')) return std::nullopt;
    if (const auto cut = rest.find_first_of("?#"); cut != rest.npos) rest = rest.substr(0, cut);
    const auto decoded = percent_decode(rest);
    if (!decoded || decoded->empty()) return std::nullopt;

    std::error_code ec;
    fs::path candidate(std::u8string(decoded->begin(), decoded->end()));
    candidate = candidate.lexically_normal();
    if (fs::exists(candidate, ec)) {
        const auto resolved = fs::canonical(candidate, ec);
        if (ec) return std::nullopt;
        candidate = resolved;
    }

    const auto rel = candidate.lexically_relative(canonical_root);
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

template <typename LookupDoc>
std::string format_locations(const Json& result, const fs::path& workspace_root, std::size_t max_bytes,
                             LookupDoc&& lookup_doc) {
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

fs::path resolve_workspace_file(const fs::path& root, const std::string& relative) {
    if (relative.empty() || !is_text(relative) || relative.find_first_of("\r\n") != relative.npos)
        throw std::runtime_error("Invalid workspace path.");
    const fs::path rel(std::u8string(relative.begin(), relative.end()));
    if (rel.has_root_path()) throw std::runtime_error("Use a workspace-relative path.");
    fs::path current = root;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") continue;
        if (part.native().front() == '.' || part.has_root_path())
            throw std::runtime_error("Parent and hidden paths are not allowed.");
        current /= part;
        std::error_code ec;
        const auto status = fs::symlink_status(current, ec);
        if (ec || !fs::exists(status)) throw std::runtime_error("File not found.");
        if (fs::is_symlink(status)) throw std::runtime_error("Symbolic links are not allowed.");
    }
    if (!fs::is_regular_file(current)) throw std::runtime_error("Expected a regular file.");
    return current;
}

} // namespace（匿名命名空间）

std::vector<std::string> split_lsp_command(std::string_view command_line) {
    return split_server_command(command_line, "LSP");
}

std::string path_to_file_uri(const fs::path& absolute_path) {
    const auto u8 = absolute_path.lexically_normal().generic_u8string();
    std::string raw(u8.begin(), u8.end());
    if (!raw.starts_with('/')) raw.insert(raw.begin(), '/');
    return "file://" + percent_encode_path(raw);
}

std::optional<std::string> uri_to_workspace_relative(std::string_view uri, const fs::path& workspace_root) {
    std::error_code ec;
    const auto canonical_root = fs::canonical(workspace_root, ec);
    if (ec) return std::nullopt;
    return uri_to_workspace_relative_canonical(uri, canonical_root);
}

struct LspClient::Impl {
    explicit Impl(LspServerConfig cfg)
        : config(std::move(cfg)), root(fs::canonical(config.workspace_root)),
          channel(config.command, [this](const Json& params) {
              if (const auto uri = params.find("uri"); uri != params.end() && uri->is_string()) {
                  const auto doc = open_docs.find(uri->get_ref<const std::string&>());
                  if (doc != open_docs.end()) doc->second.publish(params);
              }
          }) {}

    std::string_view open_doc_text(const std::string& uri, std::string_view rel = {}) const noexcept {
        if (const auto it = open_docs.find(uri); it != open_docs.end()) return it->second.text;
        if (!rel.empty()) {
            const auto canon_uri = path_to_file_uri(root / fs::path(std::u8string(rel.begin(), rel.end())));
            if (const auto it = open_docs.find(canon_uri); it != open_docs.end()) return it->second.text;
        }
        return {};
    }

    std::int64_t utf16_char_for(const std::string& uri, std::int64_t line, std::int64_t col) const noexcept {
        return lsp_detail::lsp_offset(open_doc_text(uri), line, col);
    }

    void pull_diagnostics_unlocked(const std::string& uri, const std::function<bool()>& cancelled) {
        const auto res = channel.request("textDocument/diagnostic",
                                          {{"textDocument", {{"uri", uri}}}},
                                          config.timeout, cancelled);
        if (!res.is_object()) return;
        if (const auto kind_it = res.find("kind");
            kind_it != res.end() && kind_it->is_string() && kind_it->get_ref<const std::string&>() == "unchanged") {
            return;
        }
        if (const auto items_it = res.find("items"); items_it != res.end() && items_it->is_array()) {
            open_docs.at(uri).record(*items_it);
        }
    }

    std::string ensure_open_unlocked(const std::string& relative, const std::function<bool()>& cancelled) {
        const auto abs = resolve_workspace_file(root, relative);
        std::error_code ec;
        const auto size = fs::file_size(abs, ec);
        if (ec || size > max_open_file_bytes)
            throw std::runtime_error("File is unreadable or exceeds 4 MiB.");
        std::ifstream in(abs, std::ios::binary);
        if (!in) throw std::runtime_error("Cannot open file.");
        std::string content(static_cast<std::size_t>(size), '\0');
        in.read(content.data(), static_cast<std::streamsize>(content.size()));
        if (!in || in.gcount() != static_cast<std::streamsize>(content.size()))
            throw std::runtime_error("Cannot read file.");
        if (!is_text(content)) throw std::runtime_error("Expected UTF-8 text file.");

        const auto uri = path_to_file_uri(abs);
        auto it = open_docs.find(uri);
        if (it != open_docs.end()) {
            it->second.touched = ++touch_seq;
            if (it->second.text == content) return uri;
            // Send incremental full-text didChange instead of tearing down open document state.
            // 发送全量 didChange 通知更新版本，避免反复 close/open 丢失服务端状态。
            const auto version = ++document_version;
            channel.notify("textDocument/didChange",
                            {{"textDocument", {{"uri", uri}, {"version", version}}},
                             {"contentChanges", Json::array({{{"text", content}}})}},
                            config.timeout, cancelled);
            it->second = {std::move(content), version, touch_seq};
            return uri;
        }
        if (open_docs.size() >= max_open_docs) {
            auto oldest = std::min_element(open_docs.begin(), open_docs.end(),
                                           [](const auto& a, const auto& b) {
                                               return a.second.touched < b.second.touched;
                                           });
            channel.notify("textDocument/didClose", {{"textDocument", {{"uri", oldest->first}}}},
                            config.timeout, cancelled);
            open_docs.erase(oldest);
        }
        const auto version = ++document_version;
        channel.notify("textDocument/didOpen",
                        {{"textDocument",
                          {{"uri", uri},
                           {"languageId", language_id_for(abs)},
                           {"version", version},
                           {"text", content}}}},
                        config.timeout, cancelled);
        open_docs.emplace(uri, lsp_detail::OpenDocument{std::move(content), version, ++touch_seq});
        return uri;
    }

    std::string run_document_symbols(const std::string& path, const std::function<bool()>& cancelled) {
        const std::lock_guard lock(mutex);
        const auto uri = ensure_open_unlocked(path, cancelled);
        const auto res = channel.request("textDocument/documentSymbol",
                                          {{"textDocument", {{"uri", uri}}}},
                                          config.timeout, cancelled);
        std::vector<std::string> lines;
        bool truncated = false;
        flatten_document_symbols(res, {}, lines, truncated);
        if (lines.empty()) return std::string("No symbols found.\n");
        std::string out;
        for (const auto& line : lines) out += line + '\n';
        if (truncated) out += "[symbols truncated]\n";
        return truncate_utf8(clean_output(out), config.max_output_bytes, "\n[output truncated]");
    }

    struct WorkspaceSymbols {
        std::string text;
        bool matched = false;
    };

    WorkspaceSymbols run_workspace_symbols(const std::string& query, const std::function<bool()>& cancelled) {
        const std::lock_guard lock(mutex);
        const auto res = channel.request("workspace/symbol", {{"query", query}}, config.timeout, cancelled);
        if (!res.is_array() || res.empty()) return {"No workspace symbols found.\n"};
        std::string out;
        std::size_t count = 0;
        std::size_t omitted = 0;
        bool truncated = false;
        for (const auto& sym : res) {
            if (!sym.is_object() || !sym.contains("location") || !sym["location"].is_object()) continue;
            const auto& loc = sym["location"];
            if (!loc.contains("uri") || !loc["uri"].is_string()) continue;
            const auto uri = loc["uri"].get<std::string>();
            const auto rel = uri_to_workspace_relative_canonical(uri, root);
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
            const auto pos = loc.contains("range") ? extract_start(loc["range"], open_doc_text(uri, *rel)) : std::nullopt;
            out += *rel;
            if (pos) out += ":" + std::to_string(pos->first) + ":" + std::to_string(pos->second);
            out += "  [" + symbol_kind_name(kind) + "] " + name + "\n";
            ++count;
        }
        if (out.empty()) return {omitted ? "No workspace symbols found (" + std::to_string(omitted) + " external omitted).\n"
                                        : "No workspace symbols found.\n"};
        if (omitted > 0) out += "(" + std::to_string(omitted) + " external symbol(s) omitted)\n";
        if (truncated) out += "[symbols truncated]\n";
        return {truncate_utf8(clean_output(out), config.max_output_bytes, "\n[output truncated]"), true};
    }

    std::string run_definition(const std::string& path, std::int64_t line, std::int64_t col,
                               const std::function<bool()>& cancelled) {
        const std::lock_guard lock(mutex);
        const auto uri = ensure_open_unlocked(path, cancelled);
        const auto ch = utf16_char_for(uri, line, col);
        const auto res = channel.request(
            "textDocument/definition",
            {{"textDocument", {{"uri", uri}}}, {"position", {{"line", line - 1}, {"character", ch}}}},
            config.timeout, cancelled);
        return format_locations(res, root, config.max_output_bytes,
                                [this](const std::string& u, std::string_view r) { return open_doc_text(u, r); });
    }

    std::string run_references(const std::string& path, std::int64_t line, std::int64_t col, bool include_decl,
                               const std::function<bool()>& cancelled) {
        const std::lock_guard lock(mutex);
        const auto uri = ensure_open_unlocked(path, cancelled);
        const auto ch = utf16_char_for(uri, line, col);
        const auto res = channel.request(
            "textDocument/references",
            {{"textDocument", {{"uri", uri}}},
             {"position", {{"line", line - 1}, {"character", ch}}},
             {"context", {{"includeDeclaration", include_decl}}}},
            config.timeout, cancelled);
        return format_locations(res, root, config.max_output_bytes,
                                [this](const std::string& u, std::string_view r) { return open_doc_text(u, r); });
    }

    std::string run_hover(const std::string& path, std::int64_t line, std::int64_t col,
                          const std::function<bool()>& cancelled) {
        const std::lock_guard lock(mutex);
        const auto uri = ensure_open_unlocked(path, cancelled);
        const auto ch = utf16_char_for(uri, line, col);
        const auto res = channel.request(
            "textDocument/hover",
            {{"textDocument", {{"uri", uri}}}, {"position", {{"line", line - 1}, {"character", ch}}}},
            config.timeout, cancelled);
        return format_hover(res, config.max_output_bytes);
    }

    void update_diagnostics(const std::string& uri, const std::function<bool()>& cancelled) {
        if (supports_pull_diagnostics) return pull_diagnostics_unlocked(uri, cancelled);
        // A push-only server may send configuration requests before its first report.
        // 仅推送诊断的服务端可能会在首份报告前请求配置。
        using namespace std::chrono;
        const auto& doc = open_docs.at(uri);
        const auto deadline = steady_clock::now() + milliseconds(180);
        for (std::size_t frame = 0; frame < 8; ++frame) {
            const auto left = duration_cast<milliseconds>(deadline - steady_clock::now());
            if (left <= milliseconds::zero()) break;
            const auto wait = doc.report ? std::min(left, milliseconds(10)) : left;
            if (!channel.receive(wait, cancelled)) break;
        }
    }

    std::string run_diagnostics(const std::string& path, const std::function<bool()>& cancelled) {
        const std::lock_guard lock(mutex);
        const auto uri = ensure_open_unlocked(path, cancelled);
        update_diagnostics(uri, cancelled);
        return open_docs.at(uri).render(config.max_output_bytes, false);
    }

    std::string sync_and_diagnose(const std::string& path, const std::function<bool()>& cancelled) {
        const std::lock_guard lock(mutex);
        if (channel.closed()) return {};
        const auto uri = ensure_open_unlocked(path, cancelled);
        channel.notify("textDocument/didSave", {{"textDocument", {{"uri", uri}}}}, config.timeout, cancelled);
        try {
            update_diagnostics(uri, cancelled);
        } catch (const Cancelled&) {
            throw;
        } catch (const std::runtime_error&) {
            // A diagnostic failure cannot roll back an already committed file.
            // 诊断失败不会回滚已写入的文件。
            return "[LSP diagnostics unavailable]\n";
        }
        return open_docs.at(uri).render(4096, true);
    }

    bool matches_extension(std::string_view relative_path) const noexcept {
        if (config.extensions.empty()) return true;
        std::string ext = fs::path(relative_path).extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        for (const auto& allowed : config.extensions) {
            if (allowed == ext) return true;
        }
        return false;
    }

    void close() noexcept {
        const std::lock_guard lock(mutex);
        channel.close(initialized);
    }

    LspServerConfig config;
    fs::path root;
    std::mutex mutex;
    lsp_detail::Channel channel;
    bool initialized = false;
    bool supports_pull_diagnostics = false;
    std::uint64_t touch_seq = 0;
    std::int64_t document_version = 0;
    std::map<std::string, lsp_detail::OpenDocument> open_docs;
};

LspClient::LspClient(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

LspClient::~LspClient() {
    close();
}

std::shared_ptr<LspClient> LspClient::connect(const LspServerConfig& config,
                                              const std::function<bool()>& cancelled) {
    if (config.command.empty())
        throw std::runtime_error("LSP server command cannot be empty.");
    auto impl = std::make_shared<Impl>(config);
    try {
        check_cancelled(cancelled);
        const auto root_uri = path_to_file_uri(impl->root);
        const std::lock_guard lock(impl->mutex);
        const Json caps{
            {"textDocument",
             {{"documentSymbol", {{"hierarchicalDocumentSymbolSupport", true}}},
              {"definition", Json::object()},
              {"references", Json::object()},
              {"diagnostic", Json::object()},
              {"hover", {{"contentFormat", Json::array({"plaintext", "markdown"})}}}}},
            {"workspace", {{"symbol", Json::object()}, {"configuration", true}}},
        };
        const auto root_name_u8 = impl->root.filename().generic_u8string();
        const std::string root_name(root_name_u8.begin(), root_name_u8.end());
        const auto init_result = impl->channel.request(
            "initialize",
            {{"processId", nullptr},
             {"rootUri", root_uri},
             {"capabilities", caps},
             {"workspaceFolders", Json::array({{{"uri", root_uri}, {"name", root_name}}})}},
            config.timeout, cancelled);
        if (init_result.is_object()) {
            if (const auto caps_it = init_result.find("capabilities");
                caps_it != init_result.end() && caps_it->is_object()) {
                if (const auto diag_it = caps_it->find("diagnosticProvider");
                    diag_it != caps_it->end() && !diag_it->is_null() &&
                    !(diag_it->is_boolean() && !diag_it->get<bool>())) {
                    impl->supports_pull_diagnostics = true;
                }
            }
        }
        impl->channel.notify("initialized", Json::object(), config.timeout, cancelled);
        impl->initialized = true;
        return std::shared_ptr<LspClient>(new LspClient(std::move(impl)));
    } catch (...) {
        impl->close();
        throw;
    }
}

bool LspClient::handles_path(std::string_view relative_path) const noexcept {
    return impl_ && impl_->matches_extension(relative_path);
}

std::string LspClient::sync_and_diagnose(const std::string& relative_path,
                                         const std::function<bool()>& cancelled) {
    if (!impl_) return {};
    return impl_->sync_and_diagnose(relative_path, cancelled);
}

std::vector<std::string> LspClient::register_routed_tools(ToolRegistry& registry,
                                                          std::vector<std::shared_ptr<LspClient>> clients) {
    if (clients.empty()) return {};

    std::vector<std::weak_ptr<Impl>> targets;
    targets.reserve(clients.size());
    for (const auto& client : clients) {
        if (client && client->impl_) targets.push_back(client->impl_);
    }
    return bind_tools(registry, std::move(targets));
}

std::vector<std::string> LspClient::bind_tools(ToolRegistry& registry, std::vector<std::weak_ptr<Impl>> targets) {
    if (targets.empty()) return {};

    auto pick_for = [targets](const std::string& path) -> std::shared_ptr<Impl> {
        for (const auto& weak : targets) {
            if (const auto locked = weak.lock(); locked && locked->matches_extension(path))
                return locked;
        }
        if (targets.size() == 1 && targets.front().expired())
            throw std::runtime_error("LSP server connection is closed.");
        throw std::runtime_error("No configured LSP server matches this file extension.");
    };

    const Parameter path_param{"path", ParameterType::String, "Workspace-relative file path."};
    const Parameter line_param{"line", ParameterType::Integer, "1-based line number.",
                               std::nullopt, IntegerRange{1, 1'000'000}};
    const Parameter col_param{"column", ParameterType::Integer, "1-based column number.",
                              std::nullopt, IntegerRange{1, 1'000'000}};

    registry.add_cancellable(
        {.name = "lsp_document_symbols",
         .description = "[LSP read-only] List symbols defined in one workspace file.",
         .parameters = {path_param}, .reusable = false, .parallel = false, .delegatable = false},
        [pick_for](const ToolArguments& args, const std::function<bool()>& cancelled) {
            const auto& path = std::get<std::string>(args.at("path"));
            return pick_for(path)->run_document_symbols(path, cancelled);
        });
    registry.add_cancellable(
        {.name = "lsp_workspace_symbols",
         .description = "[LSP read-only] Search symbols across configured LSP servers by name.",
         .parameters = {{"query", ParameterType::String, "Symbol search query."}},
         .reusable = false, .parallel = false, .delegatable = false},
        [targets](const ToolArguments& args, const std::function<bool()>& cancelled) {
            const auto& query = std::get<std::string>(args.at("query"));
            if (targets.size() == 1) {
                const auto server = targets.front().lock();
                if (!server) throw std::runtime_error("LSP server connection is closed.");
                return server->run_workspace_symbols(query, cancelled).text;
            }
            std::string combined;
            std::size_t max_out = 16 * 1024;
            std::size_t replied = 0;
            for (const auto& weak : targets) {
                check_cancelled(cancelled);
                const auto locked = weak.lock();
                if (!locked) continue;
                max_out = std::max(max_out, locked->config.max_output_bytes);
                try {
                    const auto part = locked->run_workspace_symbols(query, cancelled);
                    ++replied;
                    if (part.matched) combined += part.text;
                } catch (const Cancelled&) {
                    throw;
                } catch (const std::runtime_error&) {
                    // Keep successful results when another server lacks workspace symbol support.
                    // 若其他服务不支持工作区符号查询，仍保留已成功获取的结果。
                }
            }
            if (!replied) throw std::runtime_error("No LSP server completed the workspace symbol search.");
            if (combined.empty()) combined = "No workspace symbols found.\n";
            if (replied != targets.size())
                combined = "[Partial LSP results: " + std::to_string(replied) + "/" +
                           std::to_string(targets.size()) + " servers responded]\n" + combined;
            return truncate_utf8(clean_output(combined), max_out, "\n[output truncated]");
        });
    registry.add_cancellable(
        {.name = "lsp_definition",
         .description = "[LSP read-only] Find definition locations for a symbol at 1-based line and column.",
         .parameters = {path_param, line_param, col_param},
         .reusable = false, .parallel = false, .delegatable = false},
        [pick_for](const ToolArguments& args, const std::function<bool()>& cancelled) {
            const auto& path = std::get<std::string>(args.at("path"));
            return pick_for(path)->run_definition(path, std::get<std::int64_t>(args.at("line")),
                                                  std::get<std::int64_t>(args.at("column")), cancelled);
        });
    registry.add_cancellable(
        {.name = "lsp_references",
         .description = "[LSP read-only] Find workspace references to a symbol at 1-based line and column.",
         .parameters = {path_param, line_param, col_param,
                        {"include_declaration", ParameterType::Boolean,
                         "Include declaration site. Null selects false.", false}},
         .reusable = false, .parallel = false, .delegatable = false},
        [pick_for](const ToolArguments& args, const std::function<bool()>& cancelled) {
            const auto& path = std::get<std::string>(args.at("path"));
            return pick_for(path)->run_references(path, std::get<std::int64_t>(args.at("line")),
                                                  std::get<std::int64_t>(args.at("column")),
                                                  std::get<bool>(args.at("include_declaration")), cancelled);
        });
    registry.add_cancellable(
        {.name = "lsp_hover",
         .description = "[LSP read-only] Get hover type/doc info at 1-based line and column.",
         .parameters = {path_param, line_param, col_param},
         .reusable = false, .parallel = false, .delegatable = false},
        [pick_for](const ToolArguments& args, const std::function<bool()>& cancelled) {
            const auto& path = std::get<std::string>(args.at("path"));
            return pick_for(path)->run_hover(path, std::get<std::int64_t>(args.at("line")),
                                             std::get<std::int64_t>(args.at("column")), cancelled);
        });
    registry.add_cancellable(
        {.name = "lsp_diagnostics",
         .description = "[LSP read-only] Return latest server diagnostics for one workspace file.",
         .parameters = {path_param},
         .reusable = false, .parallel = false, .delegatable = false},
        [pick_for](const ToolArguments& args, const std::function<bool()>& cancelled) {
            const auto& path = std::get<std::string>(args.at("path"));
            return pick_for(path)->run_diagnostics(path, cancelled);
        });
    return {"lsp_document_symbols", "lsp_workspace_symbols", "lsp_definition",
            "lsp_references", "lsp_hover", "lsp_diagnostics"};
}

std::vector<std::string> LspClient::register_tools(ToolRegistry& registry) const {
    if (!impl_) return {};
    return bind_tools(registry, {impl_});
}

void LspClient::close() noexcept {
    if (impl_) impl_->close();
}

} // namespace mint（命名空间结束）
