#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace mint::platform {

enum class NewFileStatus { Created, Exists, Failed };
// Atomically create a new regular file without overwriting or following symlinks.
// 以原子方式创建新普通文件，禁止覆盖已有文件或跟随符号链接。
NewFileStatus write_new_file(const std::filesystem::path& path, std::string_view content) noexcept;

enum class ReadFileStatus { Ok, NotFound, NotRegular, TooLarge, Failed };
struct ReadFileResult {
    ReadFileStatus status = ReadFileStatus::Failed;
    std::string content;
};
// Open once without following symlinks, verify regular file type, and read up to max_bytes.
// 单次打开且不跟随符号链接，核验普通文件类型并最多读取 max_bytes 字节。
ReadFileResult read_regular_file(const std::filesystem::path& path, std::size_t max_bytes) noexcept;

#ifndef _WIN32
// On POSIX a hard-link fallback leaves the temporary name for identity-checked cleanup.
// POSIX 上使用硬链接回退时保留临时文件名，供核验身份后清理。
enum class Publication { Failed, Renamed, Linked };
Publication publish_exclusive(int directory, const char* temporary, const char* target) noexcept;
bool sync_descriptor(int fd) noexcept;
#endif

} // namespace mint::platform（命名空间结束）
