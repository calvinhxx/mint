#pragma once

#include <cstdio>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mint::test {

// A failing check must never satisfy a test that expects a runtime error.
// 断言失败不能被期待运行时错误的测试误判为成功。
inline void check(bool condition, std::string_view message = "Check failed",
                  std::source_location where = std::source_location::current()) {
    if (!condition) {
        const auto text = std::string(where.file_name()) + ":" + std::to_string(where.line()) +
                          " in " + where.function_name() + " - " + std::string(message);
        std::fprintf(stderr, "%s\n", text.c_str());
        std::fflush(stderr);
        throw std::logic_error(text);
    }
}

inline std::string expect_error(auto&& operation, std::source_location where = std::source_location::current()) {
    try {
        operation();
    } catch (const std::runtime_error& error) {
        return error.what();
    }
    check(false, "Expected a runtime error", where);
    return {};
}

} // namespace mint::test（命名空间结束）
