#include "config_io.h"
#include "platform/publication.h"

#include <stdexcept>
#include <utility>

namespace mint::settings_detail {

std::optional<std::string> read_regular_config_file(const std::filesystem::path& path,
                                                    std::size_t max_bytes,
                                                    std::string_view label) {
    auto read = platform::read_regular_file(path, max_bytes);
    switch (read.status) {
    case platform::ReadFileStatus::Ok: return std::move(read.content);
    case platform::ReadFileStatus::NotFound: return std::nullopt;
    case platform::ReadFileStatus::NotRegular:
        throw std::runtime_error(std::string(label) + " must be a regular file without symbolic links.");
    case platform::ReadFileStatus::TooLarge:
        if (max_bytes == 64 * 1024)
            throw std::runtime_error(std::string(label) + " exceeds 64 KiB or cannot be sized.");
        throw std::runtime_error(std::string(label) + " exceeds maximum size or cannot be sized.");
    case platform::ReadFileStatus::Failed:
        throw std::runtime_error("Cannot read " + std::string(label) + ".");
    }
    throw std::runtime_error("Cannot read " + std::string(label) + ".");
}

} // namespace mint::settings_detail（命名空间结束）
