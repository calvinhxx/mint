#include "lsp/lsp_client.h"
#include "support/check.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <cctype>
#include <filesystem>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {
using mint::test::check;

void rejected(std::string_view cmd, std::source_location where = std::source_location::current()) {
    mint::test::expect_error([&] { static_cast<void>(mint::split_lsp_command(cmd)); }, where);
}

} // namespace（匿名命名空间）

int main() {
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
}
