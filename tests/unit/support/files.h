#pragma once

#include "check.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

namespace mint::test {

inline std::string read_bytes(const std::filesystem::path& file,
                              std::source_location where = std::source_location::current()) {
    std::ifstream input(file, std::ios::binary);
    check(input.good(), "Cannot open test file", where);
    return {std::istreambuf_iterator<char>(input), {}};
}

inline void write_file(const std::filesystem::path& file, std::string_view data,
                       std::source_location where = std::source_location::current()) {
    std::ofstream output(file, std::ios::binary);
    output << data;
    output.close();
    check(output.good(), "Cannot write test file", where);
}

} // namespace mint::test（命名空间结束）
