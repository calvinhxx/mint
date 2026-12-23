#pragma once

#include "check.h"

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace mint::test {

// Keep the native encoding on Windows and distinguish an unset variable from an empty value on POSIX.
// Windows 使用原生编码，POSIX 区分未设置的环境变量与空值。
class EnvVar {
    using Path = std::filesystem::path;

public:
    explicit EnvVar(std::string_view name, const std::optional<Path>& value = std::nullopt)
        : name_(name.begin(), name.end()) {
#ifdef _WIN32
        const auto* old = ::_wgetenv(name_.c_str());
#else
        const auto* old = std::getenv(name_.c_str());
#endif
        if (old) previous_.emplace(old);
        set(value);
    }

    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    ~EnvVar() { apply(previous_); }

    void set(const std::optional<Path>& value = std::nullopt,
             std::source_location where = std::source_location::current()) const {
        check(apply(value) == 0, "Cannot set test environment", where);
    }

private:
    int apply(const std::optional<Path>& value) const noexcept {
#ifdef _WIN32
        return ::_wputenv_s(name_.c_str(), value ? value->c_str() : L"");
#else
        return value ? ::setenv(name_.c_str(), value->c_str(), 1) : ::unsetenv(name_.c_str());
#endif
    }

    Path::string_type name_;
    std::optional<Path> previous_;
};

} // namespace mint::test（命名空间结束）
