#include "commands/checkpoint_args.h"
#include "checkpoints/checkpoint_archive.h"
#include "support/check.h"

#include <filesystem>
#include <limits>
#include <source_location>
#include <string_view>

namespace {
using namespace mint;
using namespace std::string_view_literals;

using mint::test::check;

void rejected(std::string_view text, bool undo = true,
              std::source_location where = std::source_location::current()) {
    mint::test::expect_error([&] { parse_checkpoint_args(text, undo); }, where);
}

void selectors() {
    for (const bool undo : {false, true}) {
        const auto all = parse_checkpoint_args("", undo);
        check(!all.id && all.paths.empty() && !all.skip_conflicts && !all.hunks);
        const auto by_id = parse_checkpoint_args("12", undo);
        check(by_id.id == 12 && by_id.paths.empty() && !by_id.skip_conflicts);
        const auto one = parse_checkpoint_args("2026.md", undo);
        check(!one.id && one.paths == std::vector<std::string>{"2026.md"});
        const auto several = parse_checkpoint_args("  3\t./a.cpp  'docs/a b' \"用户 草稿.txt\" ", undo);
        check(several.id == 3 && !several.skip_conflicts && !several.hunks);
        check(several.paths == std::vector<std::string>{"a.cpp", "docs/a b", "用户 草稿.txt"});
        const auto literal = parse_checkpoint_args("7 -- 42 -a --skip-conflicts --", undo);
        check(literal.id == 7 && !literal.skip_conflicts);
        check(literal.paths == std::vector<std::string>{"42", "-a", "--skip-conflicts", "--"});
        check(parse_checkpoint_args("-- 0", undo).paths.at(0) == "0");
    }
    for (auto args : {"2 --skip-conflicts a b", "--skip-conflicts 2 a b"}) {
        const auto parsed = parse_checkpoint_args(args, true);
        check(parsed.id == 2 && parsed.skip_conflicts && parsed.paths == std::vector<std::string>{"a", "b"});
        rejected(args, false);
    }
    const auto skip = parse_checkpoint_args("--skip-conflicts", true);
    check(skip.skip_conflicts && !skip.hunks);

    // Paths go directly to the checkpoint selector, with no shell processing.
    // 路径直接传给检查点选择器，不交由 Shell 解释。
    const auto exact = parse_checkpoint_args(R"(*.cpp '$HOME' "it's a draft" 'a"b' " padded ")", true);
    check(exact.paths == std::vector<std::string>{"*.cpp", "$HOME", "it's a draft", "a\"b", " padded "});
    const auto quoted = parse_checkpoint_args(R"("Bob's ""draft"".txt" './   ' 'Bob''s')", true);
    check(quoted.paths == std::vector<std::string>{"Bob's \"draft\".txt", "   ", "Bob's"});
    rejected(R"("unfinished"")");
    if constexpr (std::filesystem::path::preferred_separator != '\\') {
        const auto slashes = parse_checkpoint_args(R"(dir\name "trailing\")", false);
        check(slashes.paths == std::vector<std::string>{"dir\\name", "trailing\\"});
    } else {
        rejected(R"(dir\name)");
        rejected("C:/absolute");
    }
}

void hunk_selectors() {
    const auto some = parse_checkpoint_args("4 --skip-conflicts --hunk\t3,1 \"用户 草稿.txt\"", true);
    check(some.id == 4 && some.skip_conflicts && some.paths == std::vector<std::string>{"用户 草稿.txt"});
    check(some.hunks && *some.hunks == std::vector<std::size_t>{3, 1});
    const auto all = parse_checkpoint_args("--hunks -- 42", true);
    check(!all.id && !all.skip_conflicts && all.hunks && all.hunks->empty());
    check(all.paths == std::vector<std::string>{"42"});
    const auto last = std::to_string(CheckpointArchive::max_hunks);
    const auto one = parse_checkpoint_args("--hunk " + last + " -- -dash", true);
    check(!one.id && one.hunks && *one.hunks == std::vector<std::size_t>{CheckpointArchive::max_hunks});
    check(one.paths == std::vector<std::string>{"-dash"});
    const auto literal = parse_checkpoint_args("3 -- --hunk --hunks", true);
    check(!literal.hunks && literal.paths == std::vector<std::string>{"--hunk", "--hunks"});

    // A malformed list must never fall back to undoing every hunk or an entire file.
    // 变更块列表格式错误时，不能退回到撤销全部变更块或整个文件。
    for (auto bad : {"--hunk", "--hunk 1", "--hunks", "3 --hunks --", "--hunks a b", "--hunk 1 a b",
                     "--hunks --hunk 1 a", "--hunk 1 --hunks a", "--hunks --hunks a",
                     "--hunk 1 --hunk 2 a", "a --hunks", "a --hunk 1", "--hunk -- a",
                     "--hunk 1 2 a", "--hunks 2 a", "--hunk 1 2", "--hunk 1, 2 a", "--hunk 1,1 a",
                     "--hunk 1,01 a", "--hunk 0 a", "--hunk 2,0 a", "--hunk -1 a", "--hunk +1 a",
                     "--hunk ,1 a", "--hunk 1, a", "--hunk 1,,2 a", "--hunk 1,abc a", "--hunk 3x a",
                     "--hunk 18446744073709551616 a", "--hunk 1 ../a", "--hunks /absolute"}) rejected(bad);
    rejected("--hunk " + std::to_string(CheckpointArchive::max_hunks + 1) + " a");
    rejected("--hunk 1 a", false);
    rejected("2 --hunks a", false);
}

void invalid_args() {
    for (auto bad : {"0", "+1", "-1", "1 2", "a 2", "000", "--", "1 --   ", "a --",
                     "--unknown", "--skip-conflicts --skip-conflicts", "a --skip-conflicts",
                     "--skip-conflicts --", "--skip-conflicts -oops", "\"--skip-conflicts\"",
                     "''", "\"\"", "safe ''", "1 -- \"   \"", "a 'unterminated", "'a'b", "a\"b\"",
                     ".", "./", "a/", "a/.", "../x", "a/../b", "a//b", "a/.git", ".mint", "/absolute",
                     "safe -- /other", "safe .hidden", "a a", "./a a", "a 'a'", "a\nb", "a\rb",
                     "a \"b\tc\"", "a\x1b[2J", "a\xe2\x80\xae", "a\xff"}) rejected(bad);
    rejected("--skip-conflicts", false);
    rejected("a\0b"sv);
    rejected(std::to_string(std::numeric_limits<std::size_t>::max()));
    rejected("18446744073709551616");
    rejected(std::string(CheckpointArchive::max_path + 1, 'f'));
    std::string many;
    for (std::size_t i = 0; i < CheckpointArchive::max_files; ++i)
        many += " file" + std::to_string(i);
    check(parse_checkpoint_args(many, true).paths.size() == CheckpointArchive::max_files);
    rejected(many + " overflow");
}

} // namespace（匿名命名空间）

int main() {
    selectors();
    hunk_selectors();
    invalid_args();
}
