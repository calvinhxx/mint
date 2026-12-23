#include "checkpoint_codec.h"
#include "core/hash.h"

#include <cstdint>
#include <limits>
#include <stdexcept>

namespace mint::checkpoint_codec {
namespace {

constexpr std::string_view magic = "MintCheckpoint\x01";
constexpr std::string_view hunk_magic = "MintCheckpoint\x02";
constexpr std::string_view extended_magic = "MintCheckpoint\x03";
constexpr std::string_view edit_magic = "MintCheckpointEdit\x01";
constexpr std::size_t max_scope = 16 * 1024;
static_assert(CheckpointArchive::max_hunks <= 256);

[[noreturn]] void invalid() {
    throw std::runtime_error("Invalid or incompatible checkpoint archive.");
}

// FNV-1a detects accidental corruption. The session store owns access control.
// FNV-1a 用于检测意外损坏，访问控制由会话存储负责。
std::uint64_t checksum(std::string_view bytes) {
    return fnv1a_64(bytes);
}

// Integers are little-endian. Length-prefixed strings preserve the exact file bytes.
// 整数采用小端序，带长度前缀的字符串保留文件原始字节。
void number(std::string& out, std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8)
        out += static_cast<char>((value >> shift) & 0xff);
}

void field(std::string& out, std::string_view value) {
    number(out, value.size());
    out += value;
}

struct Reader {
    std::string_view bytes;

    std::uint64_t number() {
        if (bytes.size() < 8) invalid();
        std::uint64_t value = 0;
        for (unsigned i = 0; i < 8; ++i)
            value |= std::uint64_t{static_cast<unsigned char>(bytes[i])} << (8 * i);
        bytes.remove_prefix(8);
        return value;
    }

    std::size_t count(std::size_t limit = std::numeric_limits<std::size_t>::max()) {
        const auto value = number();
        if (value > limit) invalid();
        return static_cast<std::size_t>(value);
    }

    std::string_view field(std::size_t limit) {
        const auto length = count(limit);
        if (length > bytes.size()) invalid();
        const auto text = bytes.substr(0, length);
        bytes.remove_prefix(length);
        return text;
    }
};

std::string header(std::string_view format, std::string_view scope, std::size_t reserve) {
    if (scope.empty() || scope.size() > max_scope) invalid();
    std::string out;
    out.reserve(reserve + scope.size() + 2048);
    out += format;
    field(out, scope);
    return out;
}

std::string_view payload_for(std::string_view bytes, std::string_view scope, std::string_view format,
                             std::size_t limit) {
    if (scope.empty() || scope.size() > max_scope || bytes.size() > limit || !bytes.starts_with(format) ||
        bytes.size() < format.size() + 8) invalid();
    const auto payload = bytes.substr(0, bytes.size() - 8);
    if (checksum(payload) != Reader{bytes.substr(payload.size())}.number()) invalid();
    Reader in{payload.substr(format.size())};
    if (in.field(max_scope) != scope) invalid();
    return in.bytes;
}

void append_edit(std::string& out, const ArchivedEdit& edit) {
    field(out, edit.path);
    number(out, edit.created);
    field(out, edit.before);
    field(out, edit.after);
    field(out, edit.version);
    number(out, edit.linked);
}

void read_edit(Reader& in, ArchivedEdit& edit) {
    edit.path = in.field(CheckpointArchive::max_path);
    edit.created = in.count(1) != 0;
    edit.before = in.field(CheckpointArchive::max_file);
    edit.after = in.field(CheckpointArchive::max_file);
    edit.version = in.field(CheckpointArchive::max_version);
    edit.linked = in.count(1) != 0;
}

std::string_view format(const CheckpointArchive& archive) {
    auto result = magic;
    for (const auto& turn : archive.turns)
        for (const auto& edit : turn.files) {
            if (edit.extended_hunks) return extended_magic;
            if (!edit.undone.empty()) result = hunk_magic;
        }
    return result;
}

} // namespace（匿名命名空间）

std::string encode(const CheckpointArchive& archive, std::string_view scope) {
    const auto size = archive.validate();
    const auto type = format(archive);
    auto out = header(type, scope, size);
    number(out, archive.next_id);
    number(out, archive.turns.size());
    for (const auto& turn : archive.turns) {
        number(out, turn.id);
        number(out, turn.commands);
        number(out, turn.files.size());
        for (const auto& edit : turn.files) {
            append_edit(out, edit);
            if (type == extended_magic) number(out, edit.extended_hunks);
            if (type != magic) {
                // Version 2 adds a length-prefixed list of zero-based hunk indices to each file.
                // 第 2 版为每个文件追加带长度前缀的变更块下标列表，下标从零开始。
                number(out, edit.undone.size());
                for (auto id : edit.undone) out += static_cast<char>(id - 1);
            }
        }
    }
    number(out, checksum(out));
    if (out.size() > max_size) invalid();
    return out;
}

std::string_view checked_payload(std::string_view bytes, std::string_view scope) {
    const auto type = bytes.starts_with(extended_magic) ? extended_magic :
                      bytes.starts_with(hunk_magic) ? hunk_magic : magic;
    return payload_for(bytes, scope, type, max_size);
}

CheckpointArchive decode(std::string_view bytes, std::string_view scope) {
    Reader in{checked_payload(bytes, scope)};
    const bool extended = bytes.starts_with(extended_magic);
    CheckpointArchive archive;
    archive.next_id = in.count();
    archive.turns.resize(in.count(CheckpointArchive::max_turns));
    auto remaining = CheckpointArchive::max_files;
    for (auto& turn : archive.turns) {
        turn.id = in.count();
        turn.commands = in.count(CheckpointArchive::max_commands);
        turn.files.resize(in.count(remaining));
        remaining -= turn.files.size();
        for (auto& edit : turn.files) {
            read_edit(in, edit);
            if (extended) edit.extended_hunks = in.count(1) != 0;
            if (extended || bytes.starts_with(hunk_magic)) {
                for (char index : in.field(CheckpointArchive::max_hunks))
                    edit.undone.push_back(static_cast<unsigned char>(index) + 1u);
            }
        }
    }
    if (!in.bytes.empty() || !bytes.starts_with(format(archive))) invalid();
    archive.validate();
    return archive;
}

// A turn can still return a file to its original bytes before the final checkpoint is built.
// 在生成最终检查点前，同一轮内的编辑仍可能将文件还原为最初的字节。
std::string encode_edit(const ArchivedEdit& edit, std::string_view scope) {
    if (edit.version.empty() || !edit.undone.empty()) invalid();
    CheckpointArchive::validate_edit(edit, true);
    auto out = header(edit_magic, scope, edit.before.size() + edit.after.size());
    append_edit(out, edit);
    number(out, checksum(out));
    if (out.size() > max_edit_size) invalid();
    return out;
}

std::string_view checked_edit_payload(std::string_view bytes, std::string_view scope) {
    return payload_for(bytes, scope, edit_magic, max_edit_size);
}

ArchivedEdit decode_edit(std::string_view bytes, std::string_view scope) {
    Reader in{checked_edit_payload(bytes, scope)};
    ArchivedEdit edit;
    read_edit(in, edit);
    if (!in.bytes.empty() || edit.version.empty()) invalid();
    CheckpointArchive::validate_edit(edit, true);
    return edit;
}

} // namespace mint::checkpoint_codec（命名空间结束）
