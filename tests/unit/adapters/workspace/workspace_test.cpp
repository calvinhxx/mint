#include "core/cancellation.h"
#include "core/text.h"
#include "workspace/attachments.h"
#include "workspace/workspace.h"
#include "support/check.h"
#include "support/temp_dir.h"

#include <chrono>
#include <fstream>
#include <thread>
#include <stdexcept>

namespace fs = std::filesystem;

using mint::test::check;
using mint::test::expect_error;

void search_budget(const fs::path& root) {
    const auto dir = root / "budget";
    fs::create_directory(dir);
    const mint::Workspace workspace(dir);
    constexpr auto file_bytes = 4 * 1024 * 1024;
    constexpr auto probe = 4096;
    for (int i = 0; i < 4; ++i) {
        // Four sparse binary files used to exhaust the 16 MiB budget before the search reached z.txt.
        // 过去搜索还没到 z.txt，四个稀疏二进制文件就已耗尽 16 MiB 的读取额度。
        std::ofstream(dir / ("a" + std::to_string(i)), std::ios::binary)
            .seekp(file_bytes - 1).put('\0');
    }
    std::ofstream(dir / "z.txt", std::ios::binary) << "needle\n";
    check(workspace.search(".", "needle") == "z.txt:1: needle\n");

    // A binary marker beyond the probe forces a full read. Leave six bytes for z.txt, then seven.
    // 二进制标记位于探测范围之外，必须读完整个文件。两次测试分别给 z.txt 留出 6 和 7 字节。
    for (int i = 0; i < 4; ++i) {
        std::ofstream out(dir / ("b" + std::to_string(i)), std::ios::binary);
        out << "needle" << std::string(probe - 6, 'x');
        out.seekp(file_bytes - 1).put('\0');
    }
    fs::resize_file(dir / "b3", file_bytes - 4 * probe - 6);
    check(workspace.search(".", "needle") == "[search truncated]\n");
    fs::resize_file(dir / "b3", file_bytes - 4 * probe - 7);
    check(workspace.search(".", "needle") == "z.txt:1: needle\n");
}

void sorted_listing(const fs::path& root) {
    const auto dir = root / "listing";
    fs::create_directory(dir);
    for (int i = 1120; i >= 1000; --i) std::ofstream(dir / std::to_string(i));
    fs::create_directory(dir / "000");
    std::ofstream(dir / ".hidden");
    std::string expected = "000/\n";
    for (int i = 1000; i < 1099; ++i) expected += std::to_string(i) + "\n";
    check(mint::Workspace(dir).list_files(".") == expected + "[listing truncated]\n");
}

void cancellable_scans(const fs::path& root) {
    const auto dirs = root / "dirs";
    const auto files = root / "files";
    fs::create_directory(dirs);
    fs::create_directory(files);
    for (int i = 0; i < 32; ++i) fs::create_directory(dirs / std::to_string(i));
    std::ofstream(files / "large", std::ios::binary) << std::string(1024 * 1024, 'x');
    const mint::Workspace workspace(root);

    // Poll once per work unit, without relying on threads or wall-clock timing.
    // 按处理进度触发取消，无需依赖线程或计时。
    auto interrupt = [](auto operation) {
        int polls = 0;
        try {
            operation([&] { return ++polls == 12; });
            throw std::logic_error("Workspace ignored cancellation");
        } catch (const mint::Cancelled&) {
            check(polls == 12);
        }
    };
    interrupt([&](const auto& cancel) { workspace.list_files("dirs", cancel); });
    interrupt([&](const auto& cancel) { workspace.search("dirs", "missing", 1, cancel); });
    interrupt([&](const auto& cancel) { workspace.read_file("files/large", 1, 1, cancel); });
    interrupt([&](const auto& cancel) { workspace.search("files", "missing", 1, cancel); });

    // Split a code point and the search pattern across a 64 KiB chunk boundary.
    // 让 UTF-8 码点和搜索内容同时跨越 64 KiB 的分块边界。
    std::ofstream(root / "split", std::ios::binary) << std::string(65533, '\n') << "A🌱Z\n";
    interrupt([&](const auto& cancel) { workspace.read_file("split", 65534, 1, cancel); });
    interrupt([&](const auto& cancel) { workspace.search("split", "A🌱Z", 1, cancel); });
    check(workspace.read_file("split", 65534, 1) == "65534: A🌱Z\n");
    check(workspace.search("split", "A🌱Z") == "split:65534: A🌱Z\n");
}

void completion_index(const fs::path& root) {
    using namespace std::chrono_literals;
    const auto project = root / "completion";
    const auto dir = project / "src";
    fs::create_directories(dir);
    fs::create_directories(project / "build");
    std::ofstream(project / "build/generated.cpp");
    std::ofstream(project / ".private");
    std::ofstream(project / "LICENSE");
    std::ofstream(project / ".gitignore") << "*.tmp\n";
    std::ofstream(dir / "ignore.tmp");
    std::ofstream(dir / "z_target.cpp");
    for (int i = 0; i < 2010; ++i) std::ofstream(dir / ("a_" + std::to_string(i) + ".cpp"));
    const auto complete = mint::Workspace(project).make_path_completer(20ms);
    const auto wait_for = [](auto ready) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!ready()) {
            check(std::chrono::steady_clock::now() < deadline, "Timed out waiting for path index");
            std::this_thread::sleep_for(10ms);
        }
    };
    // A path after the old cutoff is a valid first result regardless of the output limit.
    // 即使结果上限为一，原先被截断的路径也可成为首选。
    wait_for([&] { return complete("Z_target.cpp", 1) == std::vector<std::string>{"src/z_target.cpp"}; });
    check(complete("LICENSE", 0).empty());
    check(complete("./license", 1) == std::vector<std::string>{"LICENSE"});
    check(complete("a_", 8).size() == 8);
    check(complete("generated.cpp", 1).empty() && complete(".private", 1).empty());
    check(complete("ignore.tmp", 1).empty());
    // A change to an ancestor's rules invalidates descendants without changing their directory stamps.
    // 上级目录的忽略规则发生变化时，即使下级目录时间戳不变，也要更新结果。
    const auto rules = project / ".gitignore";
    const auto stamp = fs::last_write_time(rules);
    std::ofstream(rules) << "z_target.cpp\n";
    fs::last_write_time(rules, stamp + 2s);
    wait_for([&] { return !complete("ignore.tmp", 1).empty(); });
    check(complete("z_target.cpp", 1).empty());
    fs::rename(dir / "ignore.tmp", dir / "added.txt");
    fs::last_write_time(dir, fs::last_write_time(dir) + 2s);
    wait_for([&] { return !complete("added.txt", 1).empty(); });
    check(complete("ignore.tmp", 1).empty());
}

int main() {
    const mint::test::TempDir temp("workspace");
    completion_index(temp.path);
    const auto root = temp.path / "project";
    fs::create_directories(root / "src");
    fs::create_directory(root / ".git");
    std::ofstream(root / "src" / "main.cpp", std::ios::binary) << "// 你好 🌱\n";
    std::ofstream(root / "README") << "Hello";
    std::ofstream(root / ".env") << "private";
    std::ofstream(root / ".git" / "config") << "private";
    std::ofstream(temp.path / "outside") << "private";
#ifndef _WIN32
    fs::create_symlink(temp.path / "outside", root / "link");
    fs::create_directory_symlink(temp.path, root / "alias");
#endif

    const mint::Workspace workspace(root);
    check(workspace.list_files(".") == "README\nsrc/\n");
    check(workspace.list_files("./src") == "main.cpp\n");
    check(workspace.read_file("src/main.cpp") == "1: // 你好 🌱\n");
    check(workspace.read_file("README") == "1: Hello\n");
    check(workspace.search(".", "🌱") == "src/main.cpp:1: // 你好 🌱\n");
    check(workspace.search("src", "你好") == "src/main.cpp:1: // 你好 🌱\n");
    check(workspace.search("README", "hello") == "No matches.\n");
    for (auto path : {"", "..", "../outside", "src/../README", ".env", ".git/config",
                      "alias/outside", "link", "src", "missing"}) {
        expect_error([&] { workspace.read_file(path); });
    }
    expect_error([&] { workspace.read_file((root / "README").string()); });
    expect_error([&] { workspace.list_files("alias"); });
    expect_error([&] { workspace.list_files(".."); });
    expect_error([&] { workspace.list_files(".git"); });
    for (auto path : {"..", ".env", ".git", "link", "alias", "missing"}) {
        expect_error([&] { workspace.search(path, "private"); });
    }
    expect_error([&] { workspace.search((root / "README").string(), "Hello"); });
    expect_error([&] { workspace.read_file("README", 0); });
    expect_error([&] { workspace.read_file("README", 2); });
    expect_error([&] { workspace.read_file("README", 1, 0); });
    expect_error([&] { workspace.read_file("README", 1, 201); });
    expect_error([&] { workspace.search(".", ""); });
    expect_error([&] { workspace.search(".", "Hello", 0); });
    expect_error([&] { workspace.search(".", "Hello", 101); });

    fs::create_directories(root / "src" / "build");
    std::ofstream(root / "src" / "build" / "generated") << "private";
    std::ofstream(root / "binary", std::ios::binary) << std::string("private\n\0", 9);
    // Parent walks still skip build directories, while explicit paths inside them are searchable.
    // 从父目录遍历时仍跳过构建目录，但显式指定构建目录内的路径时允许搜索。
    check(workspace.search(".", "private") == "No matches.\n");
    check(workspace.search("src/build", "private") == "src/build/generated:1: private\n");
    check(workspace.search("src/build/generated", "private") == "src/build/generated:1: private\n");
    check(workspace.find_files("src/build") == "src/build/generated\n");
    // Use a separate parent directory so case-insensitive NTFS does not merge src/build and src/BUILD.
    // 使用独立父目录，避免大小写不敏感的 NTFS 将 src/build 与 src/BUILD 合并。
    fs::create_directories(root / "src" / "other" / "BUILD");
    std::ofstream(root / "src" / "other" / "BUILD" / "upper") << "private";
    check(workspace.search("src/other/BUILD", "private") == "src/other/BUILD/upper:1: private\n");
    check(workspace.search("src", "private") == "No matches.\n");
#ifndef _WIN32
    auto restricted = root / "src" / "restricted";
    std::ofstream(restricted) << "unreadable";
    fs::permissions(restricted, fs::perms::none);
    if (!std::ifstream(restricted)) {
        expect_error([&] { workspace.search("src/restricted", "unreadable"); });
        check(workspace.search("src", "你好") == "src/main.cpp:1: // 你好 🌱\n[search truncated]\n");
    }
    fs::permissions(restricted, fs::perms::owner_all);
#endif

    std::ofstream(root / "lines", std::ios::binary) << "x.y\r\n\r\nxay\nx.y";
    check(workspace.read_file("lines", 2, 2) == "2: \n3: xay\n[next_offset=4]\n");
    check(workspace.read_file("lines", 4, 1) == "4: x.y\n");
    check(workspace.search("lines", "x.y") == "lines:1: x.y\nlines:4: x.y\n");
    check(workspace.search("lines", "x.y", 1) == "lines:1: x.y\n[search truncated]\n");

    const auto large_line = std::string(9000, 'X');
    std::ofstream(root / "large") << large_line << '\n' << large_line << "\nlast\n";
    const auto page = workspace.read_file("large");
    check(page.size() <= 16384 && page == "1: " + large_line + "\n[next_offset=2]\n");
    check(workspace.read_file("large", 2) == "2: " + large_line + "\n3: last\n");
    check(workspace.search("large", "last") == "large:3: last\n");
    const auto matches = workspace.search("large", "X");
    check(matches.size() <= 16384 && matches.ends_with("[search truncated]\n"));

    {
        std::ofstream many(root / "many");
        for (int i = 1; i <= 101; ++i) many << i << '\n';
    }
    check(workspace.read_file("many").ends_with("100: 100\n[next_offset=101]\n"));
    check(workspace.read_file("many", 101) == "101: 101\n");
    check(workspace.read_file("many", 1, 200).ends_with("101: 101\n"));
    std::ofstream(root / "oversized", std::ios::binary).seekp(4 * 1024 * 1024).put('x');
    expect_error([&] { workspace.read_file("oversized"); });
    check(workspace.search("oversized", "x") == "No matches.\n");
    std::ofstream(root / "oversized", std::ios::binary) << std::string(4 * 1024 * 1024 + 1, 'x');
    check(workspace.search("oversized", "x") == "[search truncated]\n");
    std::ofstream(root / "long_line") << "alpha\n" << std::string(16385, 'X') << "\nX\n";
    check(workspace.read_file("long_line") == "1: alpha\n2: [line omitted: exceeds 12 KiB]\n3: X\n");
    check(workspace.read_file("long_line", 1, 1) == "1: alpha\n[next_offset=2]\n");
    check(workspace.read_file("long_line", 2, 1) ==
           "2: [line omitted: exceeds 12 KiB]\n[next_offset=3]\n");
    check(workspace.read_file("long_line", 3) == "3: X\n");
    check(workspace.search("long_line", "X") == "long_line:3: X\n[search truncated]\n");

    // Split a valid four-byte character across the binary probe boundary.
    // 让一个合法的四字节字符跨越二进制探测的边界。
    std::ofstream(root / "unicode", std::ios::binary) << std::string(4095, 'x') << "🌱\nfound\n";
    check(workspace.search("unicode", "found") == "unicode:2: found\n");
    for (const auto& data : {std::string("a\0b", 3), std::string("\xc2"),
                             std::string(4095, 'x') + "\xf0" + "bad"}) {
        std::ofstream(root / "invalid", std::ios::binary) << data;
        expect_error([&] { workspace.read_file("invalid"); });
        check(workspace.search("invalid", "bad") == "No matches.\n");
    }
    if (!mint::Workspace::capabilities().shell) {
        bool prompted = false;
        const auto approve = [&](std::string_view) { prompted = true; return true; };
        expect_error([&] { workspace.run_command("echo", 1, approve); });
        expect_error([&] { workspace.start_job("echo", approve); });
        expect_error([&] { workspace.run_hook("echo", "pre_turn", "{}"); });
        expect_error([&] { workspace.git_review(); });
        workspace.stop_all_jobs();
        check(!prompted && workspace.list_jobs().empty() && !workspace.sandbox_info().available);
    }
    search_budget(root);
    sorted_listing(root);
    cancellable_scans(root);

    // Case-insensitive search and linear-time glob filters.
    // 大小写不敏感搜索与线性时间 glob 过滤。
    const auto glob_dir = root / "globs";
    fs::create_directories(glob_dir / "src" / "sub");
    std::ofstream(glob_dir / "top.cpp") << "Needle\n";
    std::ofstream(glob_dir / "src" / "a.cpp") << "needle\n";
    std::ofstream(glob_dir / "src" / "b.h") << "NEEDLE\n";
    std::ofstream(glob_dir / "src" / "sub" / "c.cpp") << "NeEdLe\n";
    const mint::Workspace glob_ws(glob_dir);
    check(glob_ws.search(".", "needle", 30, {}, {false, ""}) ==
           "src/a.cpp:1: needle\nsrc/b.h:1: NEEDLE\nsrc/sub/c.cpp:1: NeEdLe\ntop.cpp:1: Needle\n");
    check(glob_ws.search(".", "needle", 30, {}, {false, "*.cpp"}) ==
           "src/a.cpp:1: needle\nsrc/sub/c.cpp:1: NeEdLe\ntop.cpp:1: Needle\n");
    check(glob_ws.search(".", "needle", 30, {}, {false, "src/*.cpp"}) == "src/a.cpp:1: needle\n");
    check(glob_ws.search(".", "needle", 30, {}, {false, "src/**/*.cpp"}) ==
           "src/a.cpp:1: needle\nsrc/sub/c.cpp:1: NeEdLe\n");
    check(glob_ws.search(".", "needle", 30, {}, {false, "**/*.cpp"}) ==
           "src/a.cpp:1: needle\nsrc/sub/c.cpp:1: NeEdLe\ntop.cpp:1: Needle\n");
    check(glob_ws.search(".", "needle", 30, {}, {false, "?.h"}) == "src/b.h:1: NEEDLE\n");
    check(glob_ws.search(".", "needle", 30, {}, {true, "*.cpp"}) == "src/a.cpp:1: needle\n");
    for (auto bad_glob : {"/abs.cpp", "../a.cpp", "src/../a.cpp", "src\\a.cpp", "bad\nglob"}) {
        expect_error([&] { glob_ws.search(".", "needle", 30, {}, {true, bad_glob}); });
    }
    // Glob-excluded large files must not consume the search byte budget.
    // 被 glob 排除的大文件不应消耗搜索字节预算。
    for (int i = 0; i < 4; ++i) {
        std::ofstream(glob_dir / ("a_skip_" + std::to_string(i) + ".bin"), std::ios::binary)
            << std::string(4 * 1024 * 1024, 'x');
    }
    std::ofstream(glob_dir / "z_hit.txt") << "target\n";
    check(glob_ws.search(".", "target", 30, {}, {true, "*.txt"}) == "z_hit.txt:1: target\n");

    // find_files and .gitignore filtering (including negation, anchored paths, and directory-only rules).
    // find_files 与 .gitignore 过滤（含否定规则、锚定路径和仅目录规则）。
    const auto ig_dir = root / "gitignore_ws";
    fs::create_directories(ig_dir / "src" / "generated");
    std::ofstream(ig_dir / ".gitignore") << "# comment\n*.log\ngenerated/\n!keep.log\n/top.tmp\n";
    std::ofstream(ig_dir / "top.tmp") << "secret-ignore\n";
    std::ofstream(ig_dir / "drop.log") << "secret-ignore\n";
    std::ofstream(ig_dir / "keep.log") << "keep-token\n";
    std::ofstream(ig_dir / "src" / "top.tmp") << "nested-tmp\n";
    std::ofstream(ig_dir / "src" / "main.cpp") << "hello\n";
    std::ofstream(ig_dir / "src" / "generated" / "gen.cpp") << "secret-ignore\n";
    const mint::Workspace ig_ws(ig_dir);
    check(ig_ws.find_files(".") == "keep.log\nsrc/main.cpp\nsrc/top.tmp\n");
    check(ig_ws.find_files(".", "*.cpp") == "src/main.cpp\n");
    check(ig_ws.find_files(".", "src/**/*.cpp") == "src/main.cpp\n");
    check(ig_ws.find_files(".", "*.tmp", 1) == "src/top.tmp\n");
    check(ig_ws.search(".", "secret-ignore") == "No matches.\n");
    check(ig_ws.search(".", "keep-token") == "keep.log:1: keep-token\n");
    expect_error([&] { ig_ws.find_files(".", "", 0); });
    expect_error([&] { ig_ws.find_files(".", "", 501); });
    expect_error([&] { ig_ws.find_files(".", "../bad"); });

    // @path[:start-end] mentions and non-overwriting Markdown export.
    // @path[:start-end] 文件引用展开与防覆盖 Markdown 导出。
    const auto m_dir = root / "mentions_ws";
    fs::create_directory(m_dir);
    std::ofstream(m_dir / "note.txt") << "one\ntwo\nthree\n";
    std::ofstream(m_dir / ".env") << "secret\n";
    const mint::Workspace m_ws(m_dir);
    check(m_ws.expand_mentions("hello @alice user@example.com") == "hello @alice user@example.com");
    const auto expanded = m_ws.expand_mentions("explain @note.txt:2-3 and @note.txt:2-3, please.");
    check(expanded.find("--- note.txt (lines 2-3) ---") != std::string::npos);
    check(expanded.find("2: two\n3: three\n") != std::string::npos);
    check(expanded.find("1: one") == std::string::npos);
    check(expanded.find("--- note.txt (lines 2-3) ---", expanded.find("--- note.txt") + 1) == std::string::npos);
    expect_error([&] { m_ws.expand_mentions("read @../outside"); });
    expect_error([&] { m_ws.expand_mentions("read @.env"); });
    expect_error([&] { m_ws.expand_mentions("read @missing.txt"); });
    expect_error([&] { m_ws.expand_mentions("read @note.txt:3-1"); });
    expect_error([&] { m_ws.expand_mentions("read @note.txt:0"); });
    m_ws.export_file("report.md", "# Title\n");
    check(m_ws.read_file("report.md") == "1: # Title\n");
    expect_error([&] { m_ws.export_file("report.md", "overwrite"); });
    expect_error([&] { m_ws.export_file("../escape.md", "bad"); });
    expect_error([&] { m_ws.export_file(".hidden.md", "bad"); });

    // Regex search, context lines, glob char classes / braces, and nested .gitignore.
    // 正则搜索、上下文行、glob 字符类/花括号展开与嵌套 .gitignore。
    const auto w2_dir = root / "wave2_ws";
    fs::create_directories(w2_dir / "src");
    std::ofstream(w2_dir / "top.gen") << "keep_top_123\n";
    std::ofstream(w2_dir / "src" / ".gitignore") << "*.gen\n";
    std::ofstream(w2_dir / "src" / "skip.gen") << "skip_nested_999\n";
    std::ofstream(w2_dir / "src" / "alpha.cpp") << "header\nfoo_42\nfooter\n";
    std::ofstream(w2_dir / "src" / "beta.h") << "one\nFOO_7\ntwo\n";
    std::ofstream(w2_dir / "src" / "9.h") << "digit\n";
    std::ofstream(w2_dir / "src" / "a.cpp") << "letter\n";
    const mint::Workspace w2_ws(w2_dir);

    check(w2_ws.search(".", "foo_[0-9]+", 30, {}, {true, "", true, 0}) == "src/alpha.cpp:2: foo_42\n");
    check(w2_ws.search(".", "foo_[0-9]+", 30, {}, {false, "*.{cpp,h}", true, 0}) ==
          "src/alpha.cpp:2: foo_42\nsrc/beta.h:2: FOO_7\n");
    expect_error([&] { w2_ws.search(".", "[unclosed", 30, {}, {true, "", true, 0}); });
    expect_error([&] { w2_ws.search(".", "(a+)+", 30, {}, {true, "", true, 0}); });
    expect_error([&] { w2_ws.search(".", "(.*)*", 30, {}, {true, "", true, 0}); });
    expect_error([&] { w2_ws.search(".", "(((((((((a)))))))))", 30, {}, {true, "", true, 0}); });
    check(w2_ws.search("src/alpha.cpp", "(foo|bar)+_42", 30, {}, {true, "", true, 0}) == "src/alpha.cpp:2: foo_42\n");
    check(w2_ws.search("src/alpha.cpp", "(f+)(o+)_42", 30, {}, {true, "", true, 0}) == "src/alpha.cpp:2: foo_42\n");
    check(w2_ws.search("src/alpha.cpp", "[a-z*+]+_42", 30, {}, {true, "", true, 0}) == "src/alpha.cpp:2: foo_42\n");
    expect_error([&] { w2_ws.search(".", "foo", 30, {}, {true, "", false, 6}); });

    const auto ctx = w2_ws.search("src/alpha.cpp", "foo_42", 30, {}, {true, "", false, 1});
    check(ctx == "src/alpha.cpp-1- header\nsrc/alpha.cpp:2: foo_42\nsrc/alpha.cpp-3- footer\n");

    check(w2_ws.find_files(".", "*.{cpp,h}") == "src/9.h\nsrc/a.cpp\nsrc/alpha.cpp\nsrc/beta.h\n");
    check(w2_ws.find_files(".", "[ab]*.cpp") == "src/a.cpp\nsrc/alpha.cpp\n");
    check(w2_ws.find_files(".", "[!0-9]*.h") == "src/beta.h\n");
    check(w2_ws.search(".", "skip_nested_999") == "No matches.\n");
    check(w2_ws.search("src", "skip_nested_999") == "No matches.\n");
    check(w2_ws.search(".", "keep_top_123") == "top.gen:1: keep_top_123\n");
    expect_error([&] { w2_ws.find_files(".", "*.{a,{b,c}}"); });
    expect_error([&] { w2_ws.find_files(".", "[z-a].cpp"); });

    // Base64 encoding and multimodal attachment validation.
    // Base64 编码与多模态附件校验。
    check(mint::base64_encode("") == "");
    check(mint::base64_encode("f") == "Zg==");
    check(mint::base64_encode("fo") == "Zm8=");
    check(mint::base64_encode("foo") == "Zm9v");
    check(mint::base64_encode("foobar") == "Zm9vYmFy");

    const auto att_dir = root / "attachments";
    fs::create_directory(att_dir);
    const std::string png_bytes("\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR", 16);
    {
        std::ofstream(att_dir / "img.png", std::ios::binary) << png_bytes;
        std::ofstream(att_dir / "doc.pdf", std::ios::binary) << "%PDF-1.7\n";
        std::ofstream(att_dir / "fake.png", std::ios::binary) << "not-a-png";
        std::ofstream(att_dir / "note.txt", std::ios::binary) << "plain text";
        std::ofstream(att_dir / "empty.png", std::ios::binary);
    }
    const auto png = mint::load_attachment(att_dir / "img.png");
    check(png.mime_type == "image/png" && png.filename == "img.png" &&
          png.raw_bytes == png_bytes.size() && png.base64_data == mint::base64_encode(png_bytes));
    const auto pdf = mint::load_attachment(att_dir / "doc.pdf");
    check(pdf.mime_type == "application/pdf" && pdf.filename == "doc.pdf");
    expect_error([&] { static_cast<void>(mint::load_attachment(att_dir / "fake.png")); });
    expect_error([&] { static_cast<void>(mint::load_attachment(att_dir / "note.txt")); });
    expect_error([&] { static_cast<void>(mint::load_attachment(att_dir / "empty.png")); });
    expect_error([&] { static_cast<void>(mint::load_attachment(att_dir / "missing.png")); });
#ifndef _WIN32
    fs::create_symlink(att_dir / "img.png", att_dir / "link.png");
    expect_error([&] { static_cast<void>(mint::load_attachment(att_dir / "link.png")); });
#endif

    // Safe project dotfiles allowlist keeps secret and internal dot paths blocked.
    // 安全的项目 dotfiles 白名单仅放行指定配置路径，敏感与内部隐藏路径仍被拦截。
    const auto dot_dir = root / "dotfiles_ws";
    fs::create_directories(dot_dir / ".github" / "workflows");
    fs::create_directories(dot_dir / ".mint");
    fs::create_directories(dot_dir / ".git");
    fs::create_directories(dot_dir / ".ssh");
    std::ofstream(dot_dir / "README.md") << "hi\n";
    std::ofstream(dot_dir / ".gitignore") << "*.o\n";
    std::ofstream(dot_dir / ".github" / "workflows" / "ci.yml") << "name: ci\n";
    std::ofstream(dot_dir / ".env") << "SECRET=1\n";
    std::ofstream(dot_dir / ".env.local") << "SECRET=2\n";
    std::ofstream(dot_dir / ".git" / "config") << "[core]\n";
    std::ofstream(dot_dir / ".mint" / "settings.json") << "{}\n";
    std::ofstream(dot_dir / ".ssh" / "id_rsa") << "key\n";
    std::ofstream(dot_dir / ".hidden") << "x\n";
    const mint::Workspace dot_ws(dot_dir);
    check(dot_ws.list_files(".") == "README.md\n");
    check(dot_ws.read_file(".gitignore") == "1: *.o\n");
    check(dot_ws.read_file(".github/workflows/ci.yml") == "1: name: ci\n");
    check(dot_ws.list_files(".github") == "workflows/\n");
    check(dot_ws.expand_mentions("check @.gitignore").find("1: *.o\n") != std::string::npos);
    for (const auto* blocked : {".env", ".env.local", ".git/config", ".mint/settings.json",
                                ".ssh/id_rsa", ".hidden", ".github/../.env"}) {
        expect_error([&] { static_cast<void>(dot_ws.read_file(blocked)); });
    }

    // Verify read_hashes evicts the least recently used entry instead of alphabetical begin().
    // 验证 read_hashes 按最近最少使用顺序淘汰，而非按字典序淘汰首项。
    if (mint::Workspace::capabilities().edit) {
        const auto lru_dir = root / "lru_ws";
        fs::create_directory(lru_dir);
        std::ofstream(lru_dir / "a_hot") << "v1\n";
        std::ofstream(lru_dir / "b_cold") << "v1\n";
        for (int i = 0; i < 510; ++i) std::ofstream(lru_dir / ("f_" + std::to_string(i))) << "v1\n";
        std::ofstream(lru_dir / "z_new") << "v1\n";
        const mint::Workspace lru_ws(lru_dir);
        static_cast<void>(lru_ws.read_file("a_hot"));
        static_cast<void>(lru_ws.read_file("b_cold"));
        for (int i = 0; i < 510; ++i) static_cast<void>(lru_ws.read_file("f_" + std::to_string(i)));
        // Refresh a_hot so b_cold becomes the least recently used entry.
        // 再次读取 a_hot 以刷新时间戳，使 b_cold 成为最久未使用的条目。
        static_cast<void>(lru_ws.read_file("a_hot"));
        static_cast<void>(lru_ws.read_file("z_new"));
        std::ofstream(lru_dir / "a_hot") << "v2\n";
        std::ofstream(lru_dir / "b_cold") << "v2\n";
        const auto approve_yes = [](std::string_view) { return true; };
        const auto approve_never = [](std::string_view) { return false; };
        expect_error([&] { static_cast<void>(lru_ws.apply({"a_hot", "v2", "v3"}, approve_never)); });
        static_cast<void>(lru_ws.apply({"b_cold", "v2", "v3"}, approve_yes));
        check(lru_ws.read_file("b_cold") == "1: v3\n");
    }

    // Search output modes (FilesWithMatches, Count) and deterministic parallel scanning (>= 16 files).
    // 搜索输出模式（FilesWithMatches、Count）与确定性并行扫描（>= 16 个文件）。
    const auto par_dir = root / "parallel_ws";
    fs::create_directory(par_dir);
    std::string expected_files;
    std::string expected_counts;
    std::string expected_content;
    for (int i = 0; i < 24; ++i) {
        const auto name = (i < 10 ? "f0" : "f") + std::to_string(i) + ".txt";
        std::ofstream out(par_dir / name);
        if (i % 3 == 0) {
            out << "alpha NeedleToken\nmiddle\nbeta NeedleToken\n";
            expected_files += name + "\n";
            expected_counts += name + ": 2\n";
            expected_content += name + ":1: alpha NeedleToken\n" + name + ":3: beta NeedleToken\n";
        } else {
            out << "unrelated content\n";
        }
    }
    const mint::Workspace par_ws(par_dir);
    mint::SearchOptions content_opts;
    content_opts.mode = mint::SearchMode::Content;
    mint::SearchOptions files_opts;
    files_opts.mode = mint::SearchMode::FilesWithMatches;
    mint::SearchOptions count_opts;
    count_opts.mode = mint::SearchMode::Count;
    check(par_ws.search(".", "NeedleToken", 30, {}, content_opts) == expected_content);
    check(par_ws.search(".", "NeedleToken", 30, {}, files_opts) == expected_files);
    check(par_ws.search(".", "NeedleToken", 30, {}, count_opts) == expected_counts);
    check(par_ws.search(".", "NeedleToken", 2, {}, files_opts) == "f00.txt\nf03.txt\n[search truncated]\n");
    check(par_ws.search(".", "NeedleToken", 2, {}, count_opts) == "f00.txt: 2\nf03.txt: 2\n[search truncated]\n");
}
