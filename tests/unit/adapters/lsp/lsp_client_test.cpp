#include "lsp/lsp_client.h"
#include "support/check.h"
#include "support/files.h"
#include "support/temp_dir.h"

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
