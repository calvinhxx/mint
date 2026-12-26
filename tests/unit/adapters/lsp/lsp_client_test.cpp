#include "lsp/lsp_client.h"
#include "support/check.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace fs = std::filesystem;

namespace {
using mint::test::check;

void rejected(std::string_view cmd, std::source_location where = std::source_location::current()) {
    mint::test::expect_error([&] { static_cast<void>(mint::split_lsp_command(cmd)); }, where);
}

std::string extract_json_id(std::string_view body) {
    const auto key = body.find("\"id\":");
    if (key == body.npos) return {};
    auto pos = key + 5;
    while (pos < body.size() && body[pos] == ' ') ++pos;
    std::string out;
    while (pos < body.size() && body[pos] >= '0' && body[pos] <= '9') out.push_back(body[pos++]);
    return out;
}

std::string extract_json_string(std::string_view body, std::string_view field) {
    const std::string needle = "\"" + std::string(field) + "\":\"";
    const auto pos = body.find(needle);
    if (pos == body.npos) return {};
    const auto start = pos + needle.size();
    const auto end = body.find('"', start);
    if (end == body.npos) return {};
    return std::string(body.substr(start, end - start));
}

void write_lsp_frame(const std::string& payload) {
    std::cout << "Content-Length: " << payload.size() << "\r\n\r\n" << payload << std::flush;
}

// Minimal stdio mock LSP server exercising implementation and call hierarchy requests.
// 最小化标准输入输出模拟 LSP 服务端，用于验证实现跳转与调用层次请求。
int run_mock_lsp_server() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::string file_uri;
    for (;;) {
        std::size_t length = 0;
        std::string header;
        bool got_header = false;
        while (std::getline(std::cin, header)) {
            if (!header.empty() && header.back() == '\r') header.pop_back();
            if (header.empty()) {
                got_header = true;
                break;
            }
            if (header.starts_with("Content-Length:")) {
                auto val = header.substr(15);
                while (!val.empty() && val.front() == ' ') val.erase(val.begin());
                length = static_cast<std::size_t>(std::stoull(val));
            }
        }
        if (!got_header || !length) break;
        std::string body(length, '\0');
        std::cin.read(body.data(), static_cast<std::streamsize>(length));
        if (!std::cin) break;
        const auto id = extract_json_id(body);
        if (body.find("\"method\":\"textDocument/didOpen\"") != body.npos) {
            const auto uri = extract_json_string(body, "uri");
            if (!uri.empty()) file_uri = uri;
            continue;
        }
        if (id.empty()) continue;
        if (body.find("\"method\":\"initialize\"") != body.npos) {
            write_lsp_frame("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":{\"capabilities\":{}}}");
        } else if (body.find("\"method\":\"shutdown\"") != body.npos) {
            write_lsp_frame("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":null}");
            break;
        } else if (body.find("\"method\":\"textDocument/implementation\"") != body.npos) {
            write_lsp_frame("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":["
                            "{\"uri\":\"" + file_uri + "\",\"range\":{\"start\":{\"line\":1,\"character\":0},\"end\":{\"line\":1,\"character\":5}}},"
                            "{\"uri\":\"file:///etc/passwd\",\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":1}}}"
                            "]}");
        } else if (body.find("\"method\":\"textDocument/prepareCallHierarchy\"") != body.npos) {
            write_lsp_frame("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":[{"
                            "\"name\":\"target_fn\",\"kind\":12,\"uri\":\"" + file_uri + "\","
                            "\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":9}},"
                            "\"selectionRange\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":9}}}]}");
        } else if (body.find("\"method\":\"callHierarchy/incomingCalls\"") != body.npos) {
            write_lsp_frame("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":[{"
                            "\"from\":{\"name\":\"caller_fn\",\"kind\":12,\"uri\":\"" + file_uri + "\","
                            "\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":5}},"
                            "\"selectionRange\":{\"start\":{\"line\":0,\"character\":4},\"end\":{\"line\":0,\"character\":9}}},"
                            "\"fromRanges\":[]},{"
                            "\"from\":{\"name\":\"outside_fn\",\"kind\":12,\"uri\":\"file:///etc/passwd\","
                            "\"range\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":1}},"
                            "\"selectionRange\":{\"start\":{\"line\":0,\"character\":0},\"end\":{\"line\":0,\"character\":1}}},"
                            "\"fromRanges\":[]}]}");
        } else if (body.find("\"method\":\"callHierarchy/outgoingCalls\"") != body.npos) {
            write_lsp_frame("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":[{"
                            "\"to\":{\"name\":\"callee_fn\",\"kind\":6,\"uri\":\"" + file_uri + "\","
                            "\"range\":{\"start\":{\"line\":1,\"character\":2},\"end\":{\"line\":1,\"character\":8}},"
                            "\"selectionRange\":{\"start\":{\"line\":1,\"character\":2},\"end\":{\"line\":1,\"character\":8}}},"
                            "\"fromRanges\":[]}]}");
        } else {
            write_lsp_frame("{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":null}");
        }
    }
    return 0;
}

} // namespace（匿名命名空间）

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--mock-lsp-server")
        return run_mock_lsp_server();
    check(mint::split_lsp_command("clangd --background-index") ==
               std::vector<std::string>({"clangd", "--background-index"}),
           "Simple LSP command split failed");
    rejected("");
    rejected("clangd 'unclosed");
    rejected("clangd\nbad");

    const mint::test::TempDir dir("lsp");
    fs::create_directory(dir.path / "src");
    mint::test::write_file(dir.path / "src/my file.cpp", "int x;\n");
    const auto canonical_root = fs::canonical(dir.path);
    const auto file = canonical_root / "src/my file.cpp";
    const auto uri = mint::path_to_file_uri(file);
    check(uri.starts_with("file:///") && uri.find("my%20file.cpp") != std::string::npos,
           "Percent-encoded file URI mismatch");

    const auto rel = mint::uri_to_workspace_relative(uri, canonical_root);
    check(rel.has_value() && *rel == "src/my file.cpp", "Failed to map workspace URI back to relative path");
    const auto unicode = canonical_root / u8"src/中文 #1.cpp";
    mint::test::write_file(unicode, "int y;\n");
    const auto unicode_uri = mint::path_to_file_uri(unicode);
    check(unicode_uri.ends_with("%20%231.cpp"), "File name should escape spaces and fragments");
    check(mint::uri_to_workspace_relative(unicode_uri, canonical_root) == "src/中文 #1.cpp");
    check(mint::uri_to_workspace_relative("file://localhost" + unicode_uri.substr(7), canonical_root) ==
          "src/中文 #1.cpp");
    if constexpr (fs::path::preferred_separator == '\\') {
        if (canonical_root.root_name().native().size() == 2) {
            auto encoded = uri;
            encoded.replace(encoded.find(':', 7), 1, "%3A");
            encoded[8] = static_cast<char>(std::tolower(static_cast<unsigned char>(encoded[8])));
            check(mint::uri_to_workspace_relative(encoded, canonical_root) == rel);
            check(!mint::uri_to_workspace_relative(encoded + "%3Astream", canonical_root));
        }
    }
    check(!mint::uri_to_workspace_relative(uri + "%FF", canonical_root));
    check(!mint::uri_to_workspace_relative("file:///etc/passwd", canonical_root).has_value(),
           "External URI should be rejected");
    check(!mint::uri_to_workspace_relative("http://example.com/a.cpp", canonical_root).has_value(),
           "Non-file URI should be rejected");
    const auto hidden = mint::path_to_file_uri(canonical_root / ".git/config");
    check(!mint::uri_to_workspace_relative(hidden, canonical_root).has_value(),
           "Hidden workspace URI should be rejected");
    const auto traversal = mint::path_to_file_uri(canonical_root / "src/../../outside.cpp");
    check(!mint::uri_to_workspace_relative(traversal, canonical_root).has_value(),
           "Traversal URI should be rejected");

#ifndef MINT_TEST_NO_PROCESS
    // Verify lsp_implementation, lsp_incoming_calls, and lsp_outgoing_calls with external URI filtering.
    // 验证 lsp_implementation、lsp_incoming_calls 与 lsp_outgoing_calls 及工作区外 URI 过滤。
    {
        const auto self_u8 = fs::absolute(argv[0]).u8string();
        const std::string self(self_u8.begin(), self_u8.end());
        mint::LspServerConfig cfg;
        cfg.workspace_root = canonical_root;
        cfg.command = {self, "--mock-lsp-server"};
        auto client = mint::LspClient::connect(cfg);
        mint::ToolRegistry registry;
        const auto names = client->register_tools(registry);
        check(std::ranges::find(names, "lsp_implementation") != names.end(), "Missing lsp_implementation");
        check(std::ranges::find(names, "lsp_incoming_calls") != names.end(), "Missing lsp_incoming_calls");
        check(std::ranges::find(names, "lsp_outgoing_calls") != names.end(), "Missing lsp_outgoing_calls");

        const mint::ToolArguments pos_args{{"path", std::string("src/my file.cpp")},
                                           {"line", std::int64_t{1}},
                                           {"column", std::int64_t{1}}};
        const auto impl_res = registry.execute({"l1", "lsp_implementation", pos_args});
        check(!impl_res.failed, impl_res.output);
        check(impl_res.output.find("src/my file.cpp:2:1") != std::string::npos, impl_res.output);
        check(impl_res.output.find("external location(s) omitted") != std::string::npos, impl_res.output);
        check(impl_res.output.find("passwd") == std::string::npos, impl_res.output);

        const auto in_res = registry.execute({"l2", "lsp_incoming_calls", pos_args});
        check(!in_res.failed, in_res.output);
        check(in_res.output.find("src/my file.cpp:1:5  [function] caller_fn") != std::string::npos, in_res.output);
        check(in_res.output.find("1 external call(s) omitted") != std::string::npos, in_res.output);
        check(in_res.output.find("outside_fn") == std::string::npos, in_res.output);

        const auto out_res = registry.execute({"l3", "lsp_outgoing_calls", pos_args});
        check(!out_res.failed, out_res.output);
        check(out_res.output.find("src/my file.cpp:2:3  [method] callee_fn") != std::string::npos, out_res.output);
        client->close();
    }
#endif
}
