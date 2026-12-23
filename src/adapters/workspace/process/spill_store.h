#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <string>
#include <string_view>

namespace mint {

// Bounded in-memory archive of truncated command outputs owned by a Workspace instance.
// 由工作区实例持有的有界内存归档，用于保存被截断的命令输出。
class SpillStore {
public:
    static constexpr std::size_t max_spill_bytes = 2 * 1024 * 1024;
    static constexpr std::size_t max_spills = 16;
    static constexpr std::size_t max_total_bytes = 8 * 1024 * 1024;
    static constexpr std::size_t max_read_bytes = 8 * 1024;
    static constexpr std::chrono::minutes ttl{30};

    std::string put(std::string content, bool capped = false);
    std::string read(std::string_view id, std::size_t offset, std::size_t limit) const;
    void prune_expired() const;
    void clear();

private:
    struct Entry {
        std::string id;
        std::string data;
        bool capped = false;
        std::chrono::steady_clock::time_point created;
    };

    void prune_before(std::chrono::steady_clock::time_point cutoff) const;

    mutable std::deque<Entry> entries_;
    mutable std::size_t total_bytes_ = 0;
    std::size_t next_id_ = 0;
};

} // namespace mint（命名空间结束）
