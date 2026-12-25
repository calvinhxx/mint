#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace mint {

enum class GlobKind { AnyDirs, AnyPath, AnySegment, AnyChar, Literal, CharClass };

struct GlobCharClass {
    std::array<std::uint64_t, 4> mask{};
    bool negated = false;

    void set(unsigned char ch) noexcept { mask[ch >> 6] |= (std::uint64_t{1} << (ch & 63u)); }
    bool test(unsigned char ch) const noexcept {
        const bool hit = (mask[ch >> 6] & (std::uint64_t{1} << (ch & 63u))) != 0;
        return negated ? !hit : hit;
    }
};

struct GlobAtom {
    GlobKind kind;
    char ch = '\0';
    std::size_t class_index = 0;
};

struct CompiledGlob {
    std::vector<std::vector<GlobAtom>> branches;
    std::vector<GlobCharClass> classes;
    bool match_relative = false;

    bool empty() const noexcept { return branches.empty(); }
    bool matches(std::string_view text) const;
};

// Compile a workspace-relative glob pattern (*, ?, **, [...], {a,b}).
// Rejects absolute paths, backslashes, control characters, and parent segments.
// 编译工作区相对路径 glob 模式（*、?、**、[...]、{a,b}）。
// 拒绝绝对路径、反斜杠、控制字符及父目录跳转分量。
CompiledGlob compile_glob(std::string_view pattern);

} // namespace mint（命名空间结束）
