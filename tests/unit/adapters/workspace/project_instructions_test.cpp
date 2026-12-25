#include "workspace/project_instructions.h"
#include "support/check.h"
#include "support/environment.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <future>
#include <stdexcept>
#include <string_view>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {
namespace fs = std::filesystem;
using mint::load_project_instructions;
using mint::make_project_resolver;

using mint::test::check;
using mint::test::write_file;

void rejected(const fs::path& root, std::string_view reason = {}) {
    try {
        load_project_instructions(root);
    } catch (const std::runtime_error& e) {
        const std::string_view message(e.what());
        check(message.find("AGENTS.md") != message.npos && message.find(reason) != message.npos);
        check(message.find("private") == message.npos && message.find("outside") == message.npos);
        return;
    }
    throw std::logic_error("Invalid project instructions accepted");
}

void invalid_target(const mint::ProjectResolver& resolve, std::string_view path, bool create = false) {
    try {
        resolve(path, create);
    } catch (const std::invalid_argument&) {
        return;
    }
    throw std::logic_error("Invalid target accepted");
}

void invalid_rules(const fs::path& root, std::string_view path, std::string_view reason) {
    try {
        make_project_resolver(root)(path, false);
    } catch (const std::runtime_error& error) {
        const std::string_view message(error.what());
        check(message.find(reason) != message.npos && message.find("private") == message.npos);
        return;
    }
    throw std::logic_error("Invalid nested rules accepted");
}

void inheritance(const fs::path& root) {
    const auto sub = root / "sub";
    const auto deep = sub / "lib" / u8"示例";
    fs::create_directories(deep);
    fs::create_directories(root / "other");
    write_file(root / "other" / "AGENTS.md", "private\xff");
    write_file(deep / "AGENTS.md", "\xef\xbb\xbfleaf\r\n");
    write_file(deep / "file.cpp", "example");
    const auto resolve = make_project_resolver(root);
    check(resolve(".", false).empty());
    const auto before = resolve("./sub//lib/./示例/file.cpp", false);
    check(before.size() == 2 && before[0].path == "sub/AGENTS.md" && before[0].text == "child");
    check(before[1].path == "sub/lib/示例/AGENTS.md" && before[1].text == "leaf\n");
    check(resolve("sub/lib/示例/new.cpp", true).size() == 2);

    // Copies share cached content and missing ancestors. New questions see changes.
    // 副本共用已缓存内容及祖先文件缺失记录，新一轮提问可读取修改。
    write_file(root / "AGENTS.md", "top");
    write_file(sub / "AGENTS.md", "new");
    write_file(sub / "lib" / "AGENTS.md", "  ");
    const auto copy = resolve;
    check(copy("sub/lib/", false).size() == 1 && copy("sub", false).front().text == "child");
    if (fs::exists(root / "SUB")) {
        const auto alias = copy("SUB/LIB", false);
        check(alias.size() == 1 && alias[0].path == "sub/AGENTS.md" && alias[0].text == "child");
    }
    const auto next = make_project_resolver(root);
    auto worker = std::async(std::launch::async, next, "sub/lib/示例", false);
    const auto rules = next("sub/lib/示例/file.cpp", false);
    check(rules.size() == 4 && worker.get().size() == 4);
    check(rules[0].path == "AGENTS.md" && rules[0].text == "top" && rules[1].text == "new");
    check(rules[2].path == "sub/lib/AGENTS.md" && rules[2].text.empty() && rules[3].text == "leaf\n");
    invalid_rules(root, "other", "other/AGENTS.md");

    for (const auto* path : {"", "/tmp", "..", "sub/../other", "sub/.hidden", "sub/not-found",
                             "sub/AGENTS.md/file", "sub/AGENTS.md/", "sub/\t", "sub/\xe2\x80\xae"})
        invalid_target(next, path);
    invalid_target(next, std::string_view("sub\0x", 5), true);
    invalid_target(next, "sub/not-found/file", true);
    invalid_target(next, std::string(4097, 'a'), true);
    fs::create_directory(root / ".github");
    write_file(root / ".github" / "AGENTS.md", "actions");
    check(next(".github/.editorconfig", true).size() == 2);
    for (const auto* path : {".github/.env", ".github/../file", ".mint", ".git", ".env"})
        invalid_target(next, path, true);
#ifdef _WIN32
    invalid_target(next, "C:root", true);
    invalid_target(next, "sub/AGENTS.md:stream", true);
#else
    // A cached layer cannot turn a replacement symlink into a valid target.
    // 命中缓存也不能允许访问已被替换为符号链接的目标。
    fs::rename(sub, root / "moved");
    fs::create_directory_symlink(root / "moved", sub);
    invalid_target(next, "sub/lib/示例/file.cpp");
    fs::remove(sub);
    fs::rename(root / "moved", sub);
    fs::create_symlink(sub / "AGENTS.md", sub / "link");
    invalid_target(next, "sub/link", true);
    fs::create_symlink(sub / "AGENTS.md", root / ".gitignore");
    invalid_target(next, ".gitignore");
    fs::remove(deep / "AGENTS.md");
    fs::create_symlink(sub / "AGENTS.md", deep / "AGENTS.md");
    invalid_rules(root, "sub/lib/示例", "links");
    fs::remove(deep / "AGENTS.md");
#endif

    const std::string limit(mint::max_project_instructions_bytes, 'a');
    write_file(root / "AGENTS.md", limit);
    write_file(sub / "AGENTS.md", limit);
    check(make_project_resolver(root)("sub", false).size() == 2);
    write_file(deep / "AGENTS.md", "x");
    invalid_rules(root, "sub/lib/示例", "32 KiB");
    write_file(sub / "AGENTS.md", limit + "x");
    invalid_rules(root, "sub", "16 KiB");
}

void global_and_claude_fallback(const fs::path& base) {
    const auto home = base / "mint-home";
    const auto ws = base / "claude-project";
    fs::create_directories(home);
    fs::create_directories(ws / "only-claude");
    fs::create_directories(ws / "both");
    const mint::test::EnvVar mint_home("MINT_HOME", home);
    write_file(home / "AGENTS.md", "global rule");
    write_file(ws / "CLAUDE.md", "root claude");
    write_file(ws / "only-claude" / "CLAUDE.md", "sub claude");
    write_file(ws / "only-claude" / "a.txt", "ok");
    write_file(ws / "both" / "AGENTS.md", "   ");
    write_file(ws / "both" / "CLAUDE.md", "ignored claude");
    write_file(ws / "both" / "b.txt", "ok");

    const auto resolve = make_project_resolver(ws);
    const auto sub = resolve("only-claude/a.txt", false);
    check(sub.size() == 3);
    check(sub[0].path == "~/.mint/AGENTS.md" && sub[0].text == "global rule");
    check(sub[1].path == "CLAUDE.md" && sub[1].text == "root claude");
    check(sub[2].path == "only-claude/CLAUDE.md" && sub[2].text == "sub claude");

    // An existing AGENTS.md (even whitespace-only) prevents fallback to CLAUDE.md.
    // 即使 AGENTS.md 仅包含空白，也不再回退读取 CLAUDE.md。
    const auto both = resolve("both/b.txt", false);
    check(both.size() == 3 && both[2].path == "both/AGENTS.md" && both[2].text.empty());
}

} // namespace（匿名命名空间）

int main() {
    using mint::max_project_instructions_bytes;
    const mint::test::TempDir temp("project-instructions");
    const auto root = temp.path / "private-project";
    const auto file = root / "AGENTS.md";
    fs::create_directories(root / "sub");
    write_file(temp.path / "AGENTS.md", "parent");
    write_file(root / "sub" / "AGENTS.md", "child");
    check(!load_project_instructions(root));

    write_file(file, "");
    check(load_project_instructions(root) == "");
    write_file(file, "\xef\xbb\xbf \t\r\n");
    check(load_project_instructions(root) == "");
    write_file(file, "\xef\xbb\xbf# 项目\r\n  示例 🙂  \r\t第二行\n");
    check(load_project_instructions(root) == "# 项目\n  示例 🙂  \n\t第二行\n");
    write_file(file, "updated");
    check(load_project_instructions(root) == "updated");

    // The bound applies to raw bytes, before stripping the BOM or normalizing line endings.
    // 按原始字节数限制大小，先检查再移除 BOM 或规范换行。
    const std::string exact(max_project_instructions_bytes, 'a');
    write_file(file, exact);
    check(load_project_instructions(root) == exact);
    write_file(file, "\xef\xbb\xbf" + exact);
    rejected(root, "16 KiB");
    write_file(file, std::string(max_project_instructions_bytes - 1, ' ') + "\r\n");
    rejected(root, "16 KiB");
    for (const auto* bad : {"\xff", "\xf0\x9f", "\x1b[2J", "\xe2\x80\xae", "\xc2\x85"}) {
        write_file(file, std::string("private") + bad);
        rejected(root, "UTF-8");
    }
    write_file(file, std::string("private\0rule", 12));
    rejected(root, "UTF-8");

#ifndef _WIN32
    write_file(file, "private");
    fs::permissions(file, fs::perms::none);
    rejected(root, "read");
    fs::permissions(file, fs::perms::owner_all);
#endif
    fs::remove(file);
    fs::create_directory(file);
    rejected(root);
    fs::remove(file);
    const auto outside = temp.path / "outside";
    write_file(outside, "private");
    fs::create_hard_link(outside, file);
    rejected(root, "links");
    fs::remove(file);
#ifndef _WIN32
    fs::create_symlink(outside, file);
    rejected(root, "links");
    fs::remove(outside);
    rejected(root, "links");
    fs::remove(file);
    check(::mkfifo(file.c_str(), 0600) == 0);
    rejected(root, "regular");
    fs::remove(file);
#endif
    check(!load_project_instructions(root));
    {
        const mint::test::EnvVar empty_home("MINT_HOME", temp.path / "empty-home");
        inheritance(root);
    }
    global_and_claude_fallback(temp.path);
}
