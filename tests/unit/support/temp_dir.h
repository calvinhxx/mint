#pragma once

#include "check.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace mint::test {

struct TempDir {
    const std::filesystem::path path;

    explicit TempDir(const std::string& name) : path(create(name)) {}

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

private:
    static std::filesystem::path create(const std::string& name) {
        const auto base = std::filesystem::temp_directory_path();
#ifdef _WIN32
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        auto dir = base / ("mint-" + name + "-" + std::to_string(suffix));
        check(std::filesystem::create_directory(dir), "Cannot create test directory");
#else
        // Keep each workspace private even when multiple test processes share /tmp.
        // 多个测试进程共用 /tmp 时，每个工作区仍仅供当前用户访问。
        auto dir = (base / ("mint-" + name + "-XXXXXX")).string();
        check(::mkdtemp(dir.data()) != nullptr, "Cannot create test directory");
#endif
        return dir;
    }
};

} // namespace mint::test（命名空间结束）
