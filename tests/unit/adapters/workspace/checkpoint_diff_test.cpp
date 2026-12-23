#include "editing/checkpoint_diff.h"
#include "core/text.h"
#include "support/check.h"

using mint::test::check;

int main() {
    using mint::checkpoint_diff;
    check(checkpoint_diff("file", false, "unchanged", "unchanged").empty());
    check(checkpoint_diff("file", true, "", "") == "--- /dev/null\n+++ b/file\n[empty file]\n");
    check(checkpoint_diff("新文件", true, "", "内容") ==
           "--- /dev/null\n+++ b/新文件\n@@ -0,0 +1,1 @@\n+内容\n\\ No newline at end of file\n");
    check(checkpoint_diff("file", false, "one\r\ntwo", "one\r\ntwo\r\n") ==
           "--- a/file\n+++ b/file\n@@ -2,1 +2,1 @@ CRLF\n-two\n\\ No newline at end of file\n+two\n");
    check(checkpoint_diff("file", false, "text\n", "") ==
           "--- a/file\n+++ b/file\n@@ -1,1 +0,0 @@\n-text\n");

    // Unchanged user lines remain outside the diff, including between two changes.
    // 未变动的用户行不出现在差异中，包括两处修改之间的内容。
    const auto diff = checkpoint_diff("src/file", false, "old\na\nb\nremove\nc\n",
                                     "new\nextra\na\nb\nc\ninsert\n");
    check(diff == "--- a/src/file\n+++ b/src/file\n"
                   "@@ -1,1 +1,2 @@\n-old\n+new\n+extra\n"
                   "@@ -4,1 +4,0 @@\n-remove\n"
                   "@@ -5,0 +6,1 @@\n+insert\n");
    const auto insert = checkpoint_diff("file", false, "start\nend\n",
                                       "start\n" + std::string(300, '\n') + "end\n");
    check(insert.find("@@ -1,0 +2,300 @@") != insert.npos && insert.find("end") == insert.npos);

    // Unsafe paths and contents must never reach the terminal.
    // 不安全的路径与内容不得传入终端。
    for (const auto* bad : {"\x1b[2J", "a\rb", "text\xe2\x80\xae", "\xff"}) {
        const auto name = checkpoint_diff(bad, true, "", "text");
        const auto body = checkpoint_diff("file", true, "", bad);
        check(name.find(bad) == name.npos && body.find(bad) == body.npos);
        check(body.ends_with("[diff hidden: unsupported control characters]\n"));
    }
    check(checkpoint_diff("file", false, "text\r\n", "text\n").find("[CRLF -> LF]") != std::string::npos);
    check(checkpoint_diff("file", false, "text\n", "text\r\n").find("[LF -> CRLF]") != std::string::npos);

    const std::string gap(4 * 1024 * 1024 - 4, '\n');
    const auto sparse = checkpoint_diff("file", false, "a\n" + gap + "b\n", "c\n" + gap + "d\n");
    check(sparse.size() < 128 && sparse.ends_with("@@ -4194302,1 +4194302,1 @@\n-b\n+d\n"));
    std::string many;
    for (int i = 0; i < 10000; ++i) many += "🌱🌱\n";
    const auto clipped = checkpoint_diff("file", true, "", many);
    check(clipped.size() <= 48 * 1024 && clipped.ends_with("[diff truncated]\n"));
    check(mint::is_text(clipped));
}
