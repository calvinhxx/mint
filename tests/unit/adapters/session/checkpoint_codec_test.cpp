#include "checkpoint_codec.h"
#include "support/check.h"

#include <limits>
#include <source_location>
#include <string_view>
#include <vector>

namespace {
using namespace mint;
using namespace mint::checkpoint_codec;
using namespace std::string_view_literals;

constexpr auto scope = "workspace\0endpoint\0会话\0id"sv;

using mint::test::check;

void rejected(auto action, std::source_location where = std::source_location::current()) {
    const auto error = test::expect_error(action, where);
    check(error.find("private") == error.npos, "Malformed archive error leaked content", where);
}

CheckpointArchive example() {
    return {8, {
        {2, 0, {{"src/hello", false, "private draft\r\n", "你好\r\n", "posix1:1", false},
                {"blank", true, "", "", "posix1:2", false}}},
        {4, 1, {{"other", false, "", "🌱", "", false}}},
        {6, 3, {{"src/hello", false, "你好\r\n", "final", "posix1:3", true},
                {"blank", false, "", "now filled", "posix1:4", true}}}
    }};
}

void invalid_archive(auto mutate, std::source_location where = std::source_location::current()) {
    auto archive = example();
    mutate(archive);
    rejected([&] { encode(archive, scope); }, where);
}

void round_trip() {
    const auto bytes = encode(example(), scope);
    check(bytes.starts_with("MintCheckpoint\x01"));
    auto restored = decode(bytes, scope);
    check(restored.next_id == 8 && restored.turns.size() == 3);
    const auto& first = restored.turns.front().files;
    check(first.size() == 2 && first[0].before == "private draft\r\n" && first[0].after == "你好\r\n");
    check(first[1].created && first[1].after.empty());
    check(restored.turns[1].files.front().version.empty());
    const auto& last = restored.turns.back();
    check(last.id == 6 && last.commands == 3 && last.files.back().linked && !last.files.back().created);
    check(last.files.front().version == "posix1:3" && last.files.front().after == "final");
    check(encode(restored, scope) == bytes);
    restored.turns[2].files.front().extended_hunks = true;
    const auto mixed = encode(restored, scope);
    check(mixed.starts_with("MintCheckpoint\x03"));
    const auto reopened = decode(mixed, scope);
    check(reopened.turns[2].files.front().extended_hunks && !reopened.turns[1].files.front().extended_hunks);
    check(encode(reopened, scope) == mixed);
    restored.turns[2].files.front().extended_hunks = false;
    check(decode(encode({8, {}}, scope), scope).next_id == 8);

    rejected([&] { decode(bytes, "workspace"); });
    rejected([&] { decode(bytes, "workspace\0endpoint\0会话\0other"sv); });
    rejected([&] { decode(bytes + "extra", scope); });
    rejected([&] { encode({}, std::string(16 * 1024 + 1, 'a')); });
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        auto damaged = bytes;
        damaged[i] ^= 1;
        rejected([&] { decode(damaged, scope); });
        rejected([&] { decode(std::string_view(bytes).substr(0, i), scope); });
    }
}

void partial_undo() {
    auto archive = example();
    auto& file = archive.turns[1].files.front();
    file.after.clear();
    file.version = "posix1:5";
    // Exercise both ends of the byte range with separate edits divided by unchanged lines.
    // 用未变动行隔开的独立修改验证字节取值范围的两端。
    for (std::size_t i = 0; i < CheckpointArchive::max_hunks; ++i) {
        const auto line = std::to_string(i) + "\n";
        file.before += "old" + line + line;
        file.after += "new" + line + line;
    }
    const auto original = encode(archive, scope);
    file.undone = {1, 129, CheckpointArchive::max_hunks};
    const auto bytes = encode(archive, scope);
    check(bytes.starts_with("MintCheckpoint\x02") && bytes.size() <= max_size);
    auto restored = decode(bytes, scope);
    check(restored.turns[1].files.front().undone == file.undone);
    check(restored.turns[0].files.back().undone.empty() && restored.turns[2].files.front().undone.empty());
    check(encode(restored, scope) == bytes);
    restored.turns[1].files.front().undone.clear();
    check(encode(restored, scope) == original);
    rejected([&] { encode_edit(file, scope); });
    rejected([&] { decode_edit(bytes, scope); });
    rejected([&] { decode(bytes, "wrong scope"); });
    auto damaged = bytes;
    damaged[damaged.size() - 9] ^= 1;
    rejected([&] { decode(damaged, scope); });
    const std::vector<std::vector<std::size_t>> invalid_ids{{0}, {2, 2}, {2, 1}, {CheckpointArchive::max_hunks + 1}};
    for (const auto& ids : invalid_ids) {
        file.undone = ids;
        rejected([&] { encode(archive, scope); });
    }
}

void recovery_record() {
    const ArchivedEdit interim{"src/hello", false, "private\r\n", "private\r\n", "stage:1", true};
    const auto bytes = encode_edit(interim, scope);
    const auto restored = decode_edit(bytes, scope);
    check(checked_edit_payload(bytes, scope).find(interim.version) != std::string_view::npos);
    check(restored.path == interim.path && restored.version == interim.version);
    check(restored.linked && !restored.created && restored.before == interim.before && restored.after == interim.after);
    const auto created = decode_edit(encode_edit({"新建", true, "", "🌱", "stage:2", false}, scope), scope);
    check(created.created && !created.linked && created.before.empty() && created.after == "🌱");

    // A journal record must never be mistaken for a completed archive, even in the same session.
    // 即使属于同一会话，写入日志记录也不能被当作完整检查点归档。
    rejected([&] { decode(bytes, scope); });
    rejected([&] { checked_payload(bytes, scope); });
    rejected([&] { checked_edit_payload(encode(example(), scope), scope); });
    rejected([&] { checked_edit_payload(bytes, "other"); });
    rejected([&] { decode_edit(encode(example(), scope), scope); });
    rejected([&] { decode_edit(bytes, "other"); });
    rejected([&] { decode_edit(bytes + "extra", scope); });
    rejected([&] { encode_edit(interim, ""); });
    rejected([&] { encode_edit({"a", false, "", "text", "", false}, scope); });
    rejected([&] { encode_edit({"a", true, "", "text", "stage:3", true}, scope); });
    rejected([&] { encode_edit({"../a", false, "old", "new", "stage:4", false}, scope); });
    rejected([&] { encode_edit({"a", false, "", "\xff", "stage:5", false}, scope); });
    auto large = interim;
    large.after.assign(CheckpointArchive::max_file + 1, 'a');
    rejected([&] { encode_edit(large, scope); });
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        auto damaged = bytes;
        damaged[i] ^= 1;
        rejected([&] { decode_edit(damaged, scope); });
        rejected([&] { decode_edit(std::string_view(bytes).substr(0, i), scope); });
    }
}

void validation() {
    for (const auto* path : {"", "/", "/tmp/name", ".", "..", "../away", "x/../escape", "x/./leaf",
                             "x//leaf", "x/", ".git/config", "src/.env", ".gitignore/child", ".github/.env",
                             ".github/../file", ".mint/settings.json", "a\nb", "a\tb", "\xe2\x80\xae", "\xff"})
        invalid_archive([&](auto& a) { a.turns[1].files[0].path = path; });
    invalid_archive([](auto& a) { a.turns[1].files[0].path.assign(1025, 'a'); });
    invalid_archive([](auto& a) { a.turns[1].files[0].version.assign(513, 'a'); });
    invalid_archive([](auto& a) { a.turns[1].files[0].version = "bad\nversion"; });
    invalid_archive([](auto& a) { a.turns[1].files[0].after = "\xff"; });
    invalid_archive([](auto& a) { a.turns[1].files[0].before = "a\0b"sv; });
    invalid_archive([](auto& a) { a.turns[1].files[0].before.assign(4 * 1024 * 1024 + 1, 'b'); });
    invalid_archive([](auto& a) { a.turns[1].files[0].after.assign(4 * 1024 * 1024 + 1, 'a'); });
    invalid_archive([](auto& a) { a.turns[0].files[1].created = false; });
    invalid_archive([](auto& a) { a.turns[0].files[0].created = true; });
    invalid_archive([](auto& a) { a.turns[0].files[1].path = "src/hello"; });
    invalid_archive([](auto& a) { a.turns[0].files[0].linked = true; });
    invalid_archive([](auto& a) { a.turns[2].files[0].before = "other"; });
    invalid_archive([](auto& a) { a.turns[1].files[0].path = "src/hello"; });
    invalid_archive([](auto& a) { a.turns[1].files.clear(); });
    invalid_archive([](auto& a) { a.turns[1].commands = 257; });
    invalid_archive([](auto& a) { a.turns[1].id = 2; });
    invalid_archive([](auto& a) { a.turns[1].id = 1; });
    invalid_archive([](auto& a) { a.turns[0].id = 0; });
    invalid_archive([](auto& a) { a.next_id = 6; });
    invalid_archive([](auto& a) { a.next_id = std::numeric_limits<std::size_t>::max(); });
    invalid_archive([](auto& a) { a.turns.resize(CheckpointArchive::max_turns + 1); });
    invalid_archive([](auto& a) { a.turns[1].files.resize(CheckpointArchive::max_files); });
}
} // namespace（匿名命名空间）

int main() {
    round_trip();
    partial_undo();
    recovery_record();
    validation();
}
