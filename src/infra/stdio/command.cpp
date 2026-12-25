#include "stdio/process.h"

#include <filesystem>
#include <stdexcept>
#include <utility>

namespace mint {

std::vector<std::string> split_server_command(std::string_view command_line, std::string_view label) {
    std::vector<std::string> tokens;
    std::string current;
    bool in_token = false;
    char quote = '\0';
    constexpr bool windows_paths = std::filesystem::path::preferred_separator == '\\';

    // Validate the whole string, including bytes consumed by an escape.
    // 校验整个字符串，包括转义符后会被直接读取的字节。
    for (const char ch : command_line) {
        if (static_cast<unsigned char>(ch) < 0x20u || ch == 0x7f)
            throw std::runtime_error(std::string(label) + " server command contains unsupported control characters.");
    }
    for (std::size_t i = 0; i < command_line.size(); ++i) {
        const char ch = command_line[i];
        if (quote != '\0') {
            if (ch == quote) {
                quote = '\0';
            } else if (quote == '"' && ch == '\\') {
                if (i + 1 >= command_line.size())
                    throw std::runtime_error(std::string(label) + " server command ends with a dangling escape.");
                const char next = command_line[++i];
                if (next == '"' || (next == '\\' && !(windows_paths && current.empty())) ||
                    (!windows_paths && (next == '$' || next == '`'))) current.push_back(next);
                else {
                    current.push_back('\\');
                    current.push_back(next);
                }
            } else {
                current.push_back(ch);
            }
            continue;
        }
        if (ch == ' ') {
            if (in_token) {
                tokens.push_back(std::move(current));
                current.clear();
                in_token = false;
            }
            continue;
        }
        in_token = true;
        if (ch == '\'' || ch == '"') {
            quote = ch;
        } else if (ch == '\\') {
            if (i + 1 >= command_line.size())
                throw std::runtime_error(std::string(label) + " server command ends with a dangling escape.");
            // Bare Windows paths contain literal separators. Keep explicit quote and space escapes.
            // Windows 裸路径含字面反斜杠，仍支持显式转义引号和空格。
            const char next = command_line[i + 1];
            if (windows_paths && next != ' ' && next != '"' && next != '\'') current.push_back('\\');
            else current.push_back(command_line[++i]);
        } else {
            current.push_back(ch);
        }
    }
    if (quote != '\0')
        throw std::runtime_error(std::string(label) + " server command has an unclosed quote.");
    if (in_token) tokens.push_back(std::move(current));
    if (tokens.empty() || tokens.front().empty())
        throw std::runtime_error(std::string(label) + " server command cannot be empty.");
    return tokens;
}

} // namespace mint（命名空间结束）
