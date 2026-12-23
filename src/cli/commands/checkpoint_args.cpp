#include "checkpoint_args.h"
#include "checkpoints/checkpoint_archive.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <stdexcept>

namespace mint {
namespace {

constexpr std::string_view whitespace = " \t";

// Quotes enclose a whole path. Backslashes and shell metacharacters are literal filename bytes.
// 引号包围完整路径。反斜杠和 Shell 元字符都按文件名原文处理。
std::string take_token(std::string_view& text, bool quoted) {
    if (quoted) {
        const auto delimiter = text.front();
        text.remove_prefix(1);
        std::string path;
        while (!text.empty()) {
            const auto end = text.find(delimiter);
            if (end == text.npos) break;
            path += text.substr(0, end);
            text.remove_prefix(end + 1);
            if (text.empty() || whitespace.find(text.front()) != whitespace.npos) return path;
            if (text.front() != delimiter) break;
            path += delimiter;
            text.remove_prefix(1);
        }
        throw std::runtime_error("Wrap the whole path in matching quotes. Double a quote inside the path.");
    }
    const auto token = text.substr(0, text.find_first_of(whitespace));
    if (token.find_first_of("\"'") != token.npos) throw std::runtime_error("Quote the whole path.");
    text.remove_prefix(token.size());
    return std::string(token);
}

bool decimal(std::string_view text) {
    return !text.empty() && text.find_first_not_of("0123456789") == text.npos;
}

std::vector<std::size_t> take_hunks(std::string_view& argument) {
    const auto start = argument.find_first_not_of(whitespace);
    if (start == argument.npos) throw std::runtime_error("Specify hunk numbers after --hunk.");
    argument.remove_prefix(start);
    auto list = argument.substr(0, argument.find_first_of(whitespace));
    argument.remove_prefix(list.size());
    std::vector<std::size_t> hunks;
    for (;;) {
        const auto comma = list.find(',');
        const auto number = list.substr(0, comma);
        std::size_t id = 0;
        const auto end = number.data() + number.size();
        const auto [ptr, error] = std::from_chars(number.data(), end, id);
        if (error != std::errc{} || ptr != end || !id || id > CheckpointArchive::max_hunks)
            throw std::runtime_error("Use comma-separated hunk numbers from /diff, e.g. --hunk 1,3.");
        if (std::find(hunks.begin(), hunks.end(), id) != hunks.end())
            throw std::runtime_error("Duplicate hunk number.");
        hunks.push_back(id);
        if (comma == list.npos) return hunks;
        list.remove_prefix(comma + 1);
    }
}

} // namespace（匿名命名空间）

CheckpointArgs parse_checkpoint_args(std::string_view argument, bool undo) {
    CheckpointArgs result;
    bool literal = false;
    while (!argument.empty()) {
        const auto start = argument.find_first_not_of(whitespace);
        if (start == argument.npos) break;
        argument.remove_prefix(start);
        const bool quoted = argument.front() == '"' || argument.front() == '\'';
        const auto word = take_token(argument, quoted);
        std::string_view token = word;
        if (!literal && !quoted && token == "--") {
            if (argument.find_first_not_of(whitespace) == argument.npos)
                throw std::runtime_error("Specify a file path after --.");
            literal = true;
            continue;
        }
        if (!literal && !quoted && token == "--skip-conflicts") {
            if (!undo || result.skip_conflicts || !result.paths.empty())
                throw std::runtime_error("Use --skip-conflicts once before the file paths in /undo.");
            result.skip_conflicts = true;
            continue;
        }
        if (!literal && !quoted && (token == "--hunk" || token == "--hunks")) {
            if (!undo || result.hunks || !result.paths.empty())
                throw std::runtime_error("Use either --hunk N[,N...] or --hunks once before the path in /undo.");
            if (token == "--hunk") result.hunks = take_hunks(argument);
            else result.hunks.emplace();
            continue;
        }
        if (!literal && !quoted && !result.id && !result.hunks && result.paths.empty() && decimal(token)) {
            const auto end = token.data() + token.size();
            const auto [ptr, error] = std::from_chars(token.data(), end, result.id);
            if (error != std::errc{} || ptr != end || !result.id ||
                result.id > std::numeric_limits<std::size_t>::max() / 2)
                throw std::runtime_error("Specify a positive checkpoint ID or use -- before a numeric filename.");
            continue;
        }
        if (!literal && (token.starts_with('-') || decimal(token) ||
                         (token.starts_with('+') && decimal(token.substr(1)))))
            throw std::runtime_error("Use -- before numeric filenames or names beginning with a dash.");
        if (token.find_first_not_of(whitespace) == token.npos)
            throw std::runtime_error("Specify a file path.");
        if (token.starts_with("./")) token.remove_prefix(2);
        if (!CheckpointArchive::valid_path(token))
            throw std::runtime_error("Specify a visible workspace-relative file path.");
        if (result.paths.size() >= CheckpointArchive::max_files)
            throw std::runtime_error("Too many checkpoint paths.");
        if (std::find(result.paths.begin(), result.paths.end(), token) != result.paths.end())
            throw std::runtime_error("Duplicate checkpoint path.");
        result.paths.emplace_back(token);
    }
    if (result.hunks && result.paths.size() != 1)
        throw std::runtime_error("Specify exactly one file path for hunk undo.");
    return result;
}

} // namespace mint（命名空间结束）
