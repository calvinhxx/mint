#include "core/cancellation.h"
#include "editing/edit_file.h"
#include "core/text.h"
#include "workspace/workspace.h"
#include "support/check.h"
#include "support/files.h"
#include "support/temp_dir.h"

#include <chrono>
#include <cstdio>
#include <iterator>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace mint;

namespace {
using mint::test::check;
using mint::test::expect_error;
using mint::test::read_bytes;
using mint::test::write_file;

void prepare_publication(const fs::path& root) {
    const auto target = root / "prepared";
    const auto absent = edit_file::read(root, "prepared", true);
    std::string staged;
    const auto created = edit_file::commit(root, "prepared", absent, "one", {}, [&](std::string_view token) {
        check(!token.empty() && token.size() <= 512 && !fs::exists(target));
        staged = token;
    });
    check(edit_file::matches_staged(staged, created));
    const auto original = edit_file::read(root, "prepared", false);
    check(edit_file::matches_staged(staged, original.identity));
    check(!edit_file::matches_staged(edit_file::version(created), original.identity));
    check(!edit_file::matches_staged(staged, absent.identity));

    // A failed persistence callback or cancellation after preparation must leave the old bytes intact.
    // 持久化回调失败或预写后取消时，必须保留原有字节。
    expect_error([&] {
        edit_file::commit(root, "prepared", original, "two", {}, [](std::string_view) {
            throw std::runtime_error("Simulated journal failure");
        });
    });
    bool prepared = false;
    try {
        edit_file::commit(root, "prepared", original, "two", [&] { return prepared; },
                          [&](std::string_view) { prepared = true; });
        throw std::logic_error("Missing cancellation after prepare");
    } catch (const Cancelled&) {}
    check(prepared && read_bytes(target) == "one");

    // A committed replacement matches the staged identity even after reopening the path.
    // 替换发布后重新打开路径，仍应匹配暂存时的文件身份。
    edit_file::commit(root, "prepared", original, "two", {}, [&](std::string_view token) {
        check(read_bytes(target) == "one" && !token.empty() && token != staged);
        staged = token;
    });
    const auto published = edit_file::read(root, "prepared", false);
    check(published.bytes == "two" && edit_file::matches_staged(staged, published.identity));
    fs::rename(target, root / "was-prepared");
    write_file(target, published.bytes);
#ifndef _WIN32
    fs::permissions(target, fs::status(root / "was-prepared").permissions());
#endif
    fs::last_write_time(target, fs::last_write_time(root / "was-prepared"));
    const auto replaced = edit_file::read(root, "prepared", false);
    check(!edit_file::matches_staged(staged, replaced.identity));

    // The final target check also covers writes made while the journal is being saved.
    // 最终目标校验也要覆盖保存日志期间发生的写入。
    expect_error([&] {
        edit_file::commit(root, "prepared", replaced, "three", {}, [&](std::string_view) {
            write_file(target, "later user edit");
        });
    });
    check(read_bytes(target) == "later user edit");
    const auto pending = edit_file::read(root, "created-during-prepare", true);
    expect_error([&] {
        edit_file::commit(root, "created-during-prepare", pending, "new", {}, [&](std::string_view) {
            write_file(root / "created-during-prepare", "user");
        });
    });
    check(read_bytes(root / "created-during-prepare") == "user");
}

} // namespace（匿名命名空间）

int main() try {
    check(is_text("\xf0\x9f\x8c", true) && !is_text("\xf0\x9f\x8c"));
    check(!is_text(std::string_view("\xf0\0\0", 3), true) && !is_text("\xed\xa0", true));
    check(!is_text("\xe0\x80", true) && !is_text("\xf4\x90", true));
    check(unsafe_display("x\x1b") && unsafe_display("\x7f") && unsafe_display(std::string_view("\0", 1)));
    expect_error([] { plan_edit({"a", "text", "bad\x1b"}, "text"); });
    expect_error([] { plan_edit({"a\nb", "x", "y"}, "x"); });
    const auto deletion = plan_edit({"name", "old\n", ""}, "old\nprivate\n");
    check(deletion.contents == "private\n" && deletion.preview.find("private") == std::string::npos);
    check(deletion.preview.find("@@ -1,1 +0,0 @@") != std::string::npos);
    check(plan_edit({"name", "old\n", ""}, "prefix old\nnext\n").preview.find("+prefix next") != std::string::npos);
    const mint::test::TempDir temp("edit");
    const auto root = temp.path / "project";
    fs::create_directories(root / "src");
    const Workspace workspace(root);
    const auto note = root / "note";
    write_file(note, "before\n");
    const EditRequest edit{"note", "before", "after"};
    expect_error([&] { workspace.apply(edit, {}); });
    bool asked = false;
    expect_error([&] {
        workspace.apply(edit, [&](const EditApproval& request) {
            check(!request.create && request.path == "note" && request.preview.find("+after") != request.preview.npos);
            asked = true;
            return false;
        });
    });
    check(asked && read_bytes(note) == "before\n");

    const auto never = [](std::string_view) -> bool {
        throw std::logic_error("Invalid edits must be rejected before asking");
    };
    for (const std::string name : {"", ".", "..", ".env", "src/.private", "../outside",
                                   "/absolute", "bad\npath", "src/../note", "missing/child", "note"}) {
        expect_error([&] { workspace.apply({name, std::nullopt, "created"}, never); });
    }
    check(!fs::exists(temp.path / "outside"));
    check(read_bytes(note) == "before\n");
    check(edit_file::version({}).empty());
    check(!edit_file::matches_staged({}, {}));
#ifdef _WIN32
    for (const auto* name : {"note:alternate", "note.", "note ", "NUL.txt", "src/CON", "src\\..\\other"})
        expect_error([&] { workspace.apply({name, std::nullopt, "created"}, never); });
    expect_error([&] { workspace.apply({"NOTE", "before", "after"}, never); });

    // A reader that refuses delete sharing must keep the approved original intact.
    // 若其他读取者不共享删除权限，批准的编辑也应保留原文件。
    const auto reader = CreateFileW(note.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(reader != INVALID_HANDLE_VALUE);
    bool approved = false;
    expect_error([&] {
        workspace.apply(edit, [&](std::string_view) {
            approved = true;
            return true;
        });
    });
    check(CloseHandle(reader) && approved && read_bytes(note) == "before\n");
#endif
    prepare_publication(root);
    const auto yes = [](std::string_view) { return true; };
    // An absent target has no durable version. A published file must match a fresh read.
    // 不存在的目标没有持久化版本。刚发布的文件必须与重新读取的结果一致。
    const auto absent = edit_file::read(root, "tracked", true);
    check(edit_file::version(absent.identity).empty());
    const auto published = edit_file::commit(root, "tracked", absent, "mine", {});
    const auto saved = edit_file::version(published);
    check(!saved.empty() && saved.size() <= 512);
    write_file(root / "unrelated", "other");
    const auto initial = edit_file::read(root, "tracked", false);
    check(edit_file::version(initial.identity) == saved);

    // Changing the file before saving must not change the token of the captured version.
    // 持久化之前发生的文件修改不能改变已捕获版本的标识。
    const auto tracked = root / "tracked";
    fs::last_write_time(tracked, fs::last_write_time(tracked) - std::chrono::hours(1));
    const auto touched = edit_file::read(root, "tracked", false);
    check(edit_file::same_target(initial, touched) && !edit_file::same_version(initial, touched));
    check(edit_file::version(touched.identity) != saved && edit_file::version(published) == saved);
    fs::rename(tracked, root / "moved-file");
    write_file(tracked, "mine");
    const auto replaced = edit_file::read(root, "tracked", false);
    check(initial.bytes == replaced.bytes && !edit_file::same_target(initial, replaced));
    check(edit_file::version(touched.identity) != edit_file::version(replaced.identity));

    const auto invalid = [&](std::string_view old_text, std::string_view new_text) {
        expect_error([&] { workspace.apply({"note", old_text, new_text}, never); });
    };
    invalid("missing", "after");
    invalid("before", "before");
    invalid("", "insert");
    invalid("before", "\x1b[2J");
    invalid("before", "hidden\xe2\x80\xae");
    invalid("before", std::string(65537, 'a'));
    invalid("before", std::string(801, '\n'));
    write_file(note, "aaa");
    invalid("aa", "b");
    write_file(note, "before\r\nmixed\n");
    invalid("before", "after");
    write_file(note, std::string("a\0b", 3));
    invalid("a", "b");
    write_file(note, "before\n");
    fs::permissions(note, fs::perms::owner_read);
    invalid("before", "after");
    fs::permissions(note, fs::perms::owner_all);
    fs::create_hard_link(note, root / "hard");
    invalid("before", "after");
    fs::remove(root / "hard");
#ifndef _WIN32
    fs::create_symlink(note, root / "link");
    fs::create_directory_symlink(temp.path, root / "alias");
    expect_error([&] { workspace.apply({"link", "before", "after"}, never); });
    expect_error([&] { workspace.apply({"alias/outside", std::nullopt, "after"}, never); });
#endif

    // The approval applies only to the exact preview and file identity.
    // 批准只对当前预览和原文件身份有效。
    expect_error([&] { workspace.apply(edit, [&](std::string_view) {
        fs::rename(note, root / "previous");
        write_file(note, "before\n");
        return true;
    }); });
    check(read_bytes(note) == "before\n");
    expect_error([&] { workspace.apply({"new", std::nullopt, "mine"}, [&](std::string_view) {
        write_file(root / "new", "someone else's file");
        return true;
    }); });
    check(read_bytes(root / "new") == "someone else's file");
    // A different directory at the same path cannot inherit approval for a new file.
    // 即使路径相同，替换后的目录也不能继承原目录的新建文件授权。
    fs::create_directory(root / "parent");
    expect_error([&] { workspace.apply({"parent/new", std::nullopt, "mine"}, [&](std::string_view) {
        fs::rename(root / "parent", root / "former-parent");
        fs::create_directory(root / "parent");
        return true;
    }); });
    check(!fs::exists(root / "parent/new") && !fs::exists(root / "former-parent/new"));
#ifndef _WIN32
    expect_error([&] { workspace.apply({"src/new", std::nullopt, "mine"}, [&](std::string_view) {
        fs::rename(root / "src", root / "moved");
        fs::create_directory_symlink(temp.path, root / "src");
        return true;
    }); });
    check(!fs::exists(temp.path / "new") && !fs::exists(root / "moved/new"));
#endif

    // Cancel after staging the temporary file. The original and directory must stay intact.
    // 暂存文件创建后取消，原文件和目录中都不应留下改动。
    bool stopped = false;
    try {
        workspace.apply(edit, yes, [&] {
            for (const auto& entry : fs::directory_iterator(root))
                if (entry.path().filename().string().starts_with(".mint-")) return true;
            return false;
        });
    } catch (const Cancelled&) {
        stopped = true;
    }
    check(stopped && read_bytes(note) == "before\n");
    for (const auto& entry : fs::directory_iterator(root))
        check(!entry.path().filename().string().starts_with(".mint-"));

    write_file(note, "keep\r\ntext: 你好\r\nlast");
#ifndef _WIN32
    fs::permissions(note, fs::perms::owner_all);
#endif
    workspace.apply({"note", "你好\nlast", "hello\nend"}, [&](std::string_view diff) {
        check(diff.find("@@ -2,2 +2,2 @@") != diff.npos);
        check(diff.find("-text: 你好") != diff.npos && diff.find("+text: hello") != diff.npos);
        check(diff.find("No newline at end of file") != diff.npos);
        return true;
    });
    check(read_bytes(note) == "keep\r\ntext: hello\r\nend");
#ifndef _WIN32
    check(fs::status(note).permissions() == fs::perms::owner_all);
#endif
    workspace.apply({"新建.txt", std::nullopt, ""}, yes);
    workspace.apply({"新建.txt", "", "🌱\n"}, yes);
    check(read_bytes(root / u8"新建.txt") == "🌱\n");
#ifndef _WIN32
    check(fs::status(root / u8"新建.txt").permissions() == (fs::perms::owner_read | fs::perms::owner_write));
#endif

    // replace_all updates every occurrence with multi-hunk preview and rejects empty old_text.
    // replace_all 批量替换全部匹配并生成多块预览，同时拒绝空 old_text。
    const auto batch = root / "batch.txt";
    write_file(batch, "alpha\nkeep1\nkeep2\nalpha\n");
    const auto multi_plan = plan_edit({"batch.txt", "alpha", "omega", true}, "alpha\nkeep1\nkeep2\nalpha\n");
    check(multi_plan.replacements == 2);
    check(multi_plan.contents == "omega\nkeep1\nkeep2\nomega\n");
    check(multi_plan.preview.find("@@ -1,1 +1,1 @@") != multi_plan.preview.npos &&
          multi_plan.preview.find("@@ -4,1 +4,1 @@") != multi_plan.preview.npos);
    expect_error([&] { plan_edit({"batch.txt", "", "omega", true}, "alpha\n"); });
    const auto multi_msg = workspace.apply({"batch.txt", "alpha", "omega", true}, yes);
    check(multi_msg == "Applied 2 replacements." && read_bytes(batch) == "omega\nkeep1\nkeep2\nomega\n");

    // Stale-read conflict detection blocks overwriting external changes since read_file().
    // 过期读取冲突检测会阻止覆盖 read_file() 之后磁盘上的外部修改。
    const auto watched = root / "watched.txt";
    write_file(watched, "v1\n");
    static_cast<void>(workspace.read_file("watched.txt"));
    write_file(watched, "v1-external\n");
    expect_error([&] { workspace.apply({"watched.txt", "v1", "v2"}, never); });
    check(read_bytes(watched) == "v1-external\n");
    static_cast<void>(workspace.read_file("watched.txt"));
    workspace.apply({"watched.txt", "v1-external", "v2"}, yes);
    workspace.apply({"watched.txt", "v2", "v3"}, yes);
    check(read_bytes(watched) == "v3\n");

    // Multi-hunk apply_edits applies sequentially, stays atomic on failure, and supports checkpoints/dotfiles.
    // 多块 apply_edits 按序执行，失败时保持原子性，并支持检查点回滚与安全 dotfile 编辑。
    const auto multi = root / "multi.txt";
    write_file(multi, "one\nfoo\ntwo\nfoo\nthree\n");
    int approvals = 0;
    const auto count_yes = [&](std::string_view) { ++approvals; return true; };
    const auto bad_multi = MultiEditRequest{"multi.txt", {{"one", "ONE"}, {"missing", "X"}}};
    expect_error([&] { workspace.apply_edits(bad_multi, never); });
    check(read_bytes(multi) == "one\nfoo\ntwo\nfoo\nthree\n");

    Workspace cp_ws(root);
    const auto history = cp_ws.enable_checkpoints();
    history->begin_turn();
    static_cast<void>(cp_ws.read_file("multi.txt"));
    const auto ok_multi = MultiEditRequest{"multi.txt", {{"one", "ONE"}, {"foo", "BAR", true}}};
    const auto summary = cp_ws.apply_edits(ok_multi, count_yes);
    check(approvals == 1 && summary == "Applied 3 replacements across 2 edits.");
    check(read_bytes(multi) == "ONE\nBAR\ntwo\nBAR\nthree\n");
    static_cast<void>(history->finish_turn());
    static_cast<void>(history->undo(0, yes));
    check(read_bytes(multi) == "one\nfoo\ntwo\nfoo\nthree\n");

    history->begin_turn();
    static_cast<void>(cp_ws.read_file("multi.txt"));
    write_file(multi, "external\n");
    expect_error([&] { cp_ws.apply_edits({"multi.txt", {{"external", "bad"}}}, never); });
    static_cast<void>(history->finish_turn());

    const auto fmt = root / ".clang-format";
    write_file(fmt, "IndentWidth: 2\n");
    history->begin_turn();
    cp_ws.apply({".clang-format", "IndentWidth: 2", "IndentWidth: 4"}, yes);
    check(read_bytes(fmt) == "IndentWidth: 4\n");
    static_cast<void>(history->finish_turn());
    history->restore(history->archive());
    history->undo(0, yes);
    check(read_bytes(fmt) == "IndentWidth: 2\n");
    // Expanded edit limits accept >16 KiB and >200 lines up to 64 KiB / 800 lines.
    // 扩展后的编辑上限允许超过 16 KiB / 200 行（最多 64 KiB / 800 行）。
    std::string big_text;
    for (int i = 0; i < 250; ++i) big_text += "line-" + std::to_string(i) + "-" + std::string(80, 'x') + "\n";
    check(big_text.size() > 16384 && big_text.size() < 65536);
    workspace.apply({"big.txt", std::nullopt, big_text}, yes);
    check(read_bytes(root / "big.txt") == big_text);

    // Resilient edit matching recovers trailing-whitespace drift and uniform space-indentation drift,
    // while still rejecting ambiguous blocks and tab-indented mismatches.
    // 弹性编辑匹配可恢复行尾空白差异和统一空格缩进偏移，同时继续拒绝歧义块与制表符缩进失配。
    const auto ws_drift = plan_edit(
        {"drift.cpp", "    int a = 1;\n    int b = 2;\n", "    int a = 10;\n    int b = 20;\n"},
        "void f() {\n    int a = 1;  \n    int b = 2;\t\n}\n");
    check(ws_drift.contents == "void f() {\n    int a = 10;\n    int b = 20;\n}\n");

    const auto indent_drift = plan_edit(
        {"indent.cpp", "  if (ok) {\n    run();\n  }\n", "  if (ok) {\n    run_fast();\n  }\n"},
        "void f() {\n      if (ok) {\n        run();\n      }\n}\n");
    check(indent_drift.contents == "void f() {\n      if (ok) {\n        run_fast();\n      }\n}\n");
    const auto crlf_drift = plan_edit({"indent.cpp", "a\n\nb", "c\n\nd"},
                                      "  a\r\n\r\n  b\r\nend\r\n");
    check(crlf_drift.contents == "  c\r\n\r\n  d\r\nend\r\n");
    expect_error([] { plan_edit({"indent.cpp", "a\nb", "x\ny"}, "\ta\n\tb\n"); });
    expect_error([] { plan_edit({"indent.cpp", "  \n", "x\n"}, "a\n\nb\n"); });
    expect_error([] { plan_edit({"indent.cpp", "a\nb", "x\ny", true}, "  a\n  b\n"); });
    expect_error([] {
        const std::string padding(1024, ' ');
        plan_edit({"indent.cpp", "a\nb", std::string(512, 'a') + std::string(1000, '\n')},
                  padding + "a\n" + padding + "b\n");
    });

    // Ambiguous resilient match must still fail cleanly.
    // 存在多处弹性匹配时必须明确报错，禁止猜测。
    expect_error([] {
        plan_edit({"dup.cpp", "  if (ok) {\n    run();\n  }\n", "  if (ok) {\n    stop();\n  }\n"},
                  "void f() {\n    if (ok) {\n      run();\n    }\n    if (ok) {\n      run();\n    }\n}\n");
    });

    // Multi-hunk apply_edits also supports resilient matching per hunk.
    // 多块 apply_edits 同样在每个 hunk 上支持弹性匹配。
    const auto multi_resilient = plan_multi_edit(
        {"multi_resilient.cpp",
         {{"    alpha();\n", "    alpha_v2();\n"},
          {"  if (ready) {\n    beta();\n  }\n", "  if (ready) {\n    beta_v2();\n  }\n"}}},
        "void f() {\n    alpha();  \n      if (ready) {\n        beta();\n      }\n}\n");
    check(multi_resilient.contents ==
          "void f() {\n    alpha_v2();\n      if (ready) {\n        beta_v2();\n      }\n}\n");

    // create_file supports up to 256 KiB / 4000 lines with a concise preview summary beyond 600 lines.
    // create_file 支持最高 256 KiB / 4000 行，超过 600 行时预览折叠并保留完整文件内容。
    std::string large_create;
    for (int i = 0; i < 1500; ++i) large_create += "row-" + std::to_string(i) + "\n";
    const auto large_plan = plan_edit({"large_new.txt", std::nullopt, large_create}, "");
    check(large_plan.contents == large_create);
    check(large_plan.preview.find("+... [900 additional lines in new file] ...") != std::string::npos);
    workspace.apply({"large_new.txt", std::nullopt, large_create}, yes);
    check(read_bytes(root / "large_new.txt") == large_create);
    expect_error([] { plan_edit({"too_big.txt", std::nullopt, std::string(256 * 1024 + 1, 'a')}, ""); });
    expect_error([] { plan_edit({"too_long.txt", std::nullopt, std::string(4001, '\n')}, ""); });

    // create_parents creates missing directories only after approval and integrates with checkpoints.
    // create_parents 仅在审批通过后创建缺失父目录，并与检查点兼容。
    expect_error([&] { workspace.apply({"nested/dir/declined.txt", std::nullopt, "no\n", false, true},
                                       [](std::string_view) { return false; }); });
    check(!fs::exists(root / "nested"));
    expect_error([&] { workspace.apply({"nested/.env/secret.txt", std::nullopt, "no\n", false, true}, never); });
#ifndef _WIN32
    expect_error([&] { workspace.apply({"alias/sub/escape.txt", std::nullopt, "no\n", false, true}, never); });
#endif
    history->begin_turn();
    check(cp_ws.apply({"nested/dir/created.txt", std::nullopt, "ok\n", false, true}, yes) == "Created file.");
    check(read_bytes(root / "nested/dir/created.txt") == "ok\n");
    static_cast<void>(history->finish_turn());
    static_cast<void>(history->undo(0, yes));
    check(!fs::exists(root / "nested/dir/created.txt"));

    // delete_file and move_file require approval, enforce safety checks, and report checkpoint notice.
    // delete_file 与 move_file 需要审批、执行安全校验，并明确提示不计入文件撤销检查点。
    write_file(root / "del_me.txt", "bye\n");
    expect_error([&] { cp_ws.delete_file("del_me.txt", [](std::string_view) { return false; }); });
    check(read_bytes(root / "del_me.txt") == "bye\n");
    static_cast<void>(cp_ws.read_file("del_me.txt"));
    write_file(root / "del_me.txt", "changed\n");
    expect_error([&] { cp_ws.delete_file("del_me.txt", never); });
    static_cast<void>(cp_ws.read_file("del_me.txt"));
    const auto del_msg = cp_ws.delete_file("del_me.txt", yes);
    check(!fs::exists(root / "del_me.txt") && del_msg.find("not tracked in file undo checkpoints") != std::string::npos);
    expect_error([&] { cp_ws.delete_file(".env", never); });
    expect_error([&] { cp_ws.delete_file("src", never); });
#ifndef _WIN32
    expect_error([&] { cp_ws.delete_file("link", never); });
#endif

    write_file(root / "src_mv.txt", "payload\n");
    write_file(root / "taken.txt", "keep\n");
#ifndef _WIN32
    fs::permissions(root / "src_mv.txt",
                    fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                        fs::perms::others_read | fs::perms::others_exec);
#endif
    expect_error([&] { cp_ws.move_file("src_mv.txt", "src_mv.txt", never); });
    expect_error([&] { cp_ws.move_file("src_mv.txt", "taken.txt", never); });
    expect_error([&] { cp_ws.move_file("src_mv.txt", "mv_dir/sub/dst.txt", never, {}, false); });
    expect_error([&] { cp_ws.move_file("src_mv.txt", "dst_mv.txt", [](std::string_view) { return false; }); });
    check(fs::exists(root / "src_mv.txt") && !fs::exists(root / "dst_mv.txt"));
    static_cast<void>(cp_ws.read_file("src_mv.txt"));
    std::string move_source;
    const auto capture_move_yes = [&](const EditApproval& req) {
        move_source = std::string(req.source_path);
        return true;
    };
    const auto mv_msg = cp_ws.move_file("src_mv.txt", "mv_dir/sub/dst.txt", capture_move_yes, {}, true);
    check(move_source == "src_mv.txt");
    check(!fs::exists(root / "src_mv.txt") && read_bytes(root / "mv_dir/sub/dst.txt") == "payload\n" &&
          mv_msg.find("not tracked in file undo checkpoints") != std::string::npos);
#ifndef _WIN32
    check((fs::status(root / "mv_dir/sub/dst.txt").permissions() & fs::perms::owner_exec) == fs::perms::owner_exec);
#endif
    // Recreating a deleted or moved-from file must not trip a stale read hash.
    // 删除或移走文件后，在同一路径重新创建或编辑不得触发过期哈希误报。
    history->begin_turn();
    write_file(root / "del_me.txt", "recreated\n");
    cp_ws.apply({"del_me.txt", "recreated", "updated"}, yes);
    check(read_bytes(root / "del_me.txt") == "updated\n");
    write_file(root / "src_mv.txt", "recreated\n");
    cp_ws.apply({"src_mv.txt", "recreated", "updated"}, yes);
    check(read_bytes(root / "src_mv.txt") == "updated\n");
    static_cast<void>(history->finish_turn());

    // A verified replacement and its undo must leave no staging or backup files.
    // 经核验的替换和撤销不应留下暂存文件或备份文件。
    for (const auto& entry : fs::directory_iterator(root))
        check(!entry.path().filename().generic_u8string().starts_with(u8".mint-"));
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
