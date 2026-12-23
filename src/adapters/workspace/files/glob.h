#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mint::workspace_detail {

enum class GlobKind { AnyDirs, AnyPath, AnySegment, AnyChar, Literal, CharClass };

struct CharClass {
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
    std::vector<CharClass> classes;
    bool match_relative = false;

    bool empty() const noexcept { return branches.empty(); }
    bool matches(std::string_view text) const;
};

CompiledGlob compile_glob(std::string_view pattern);

class GitIgnore {
public:
    bool empty() const noexcept { return rules_.empty(); }
    bool ignored(std::string_view rel_path, std::string_view name, bool is_dir) const;
    bool apply(std::string_view rel_path, std::string_view name, bool is_dir, bool current) const;

private:
    struct Rule {
        CompiledGlob glob;
        std::string prefix;
        bool anchored = false;
        bool dir_only = false;
        bool negated = false;
    };
    friend GitIgnore load_gitignore(const std::filesystem::path& directory, std::string_view rel_prefix);
    std::vector<Rule> rules_;
};

GitIgnore load_gitignore(const std::filesystem::path& directory, std::string_view rel_prefix = {});

} // namespace mint::workspace_detail（命名空间结束）
