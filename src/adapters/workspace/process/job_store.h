#pragma once

#include "shell_process.h"

#include <mutex>
#include <vector>

namespace mint {

// The store serializes capacity checks and process creation. Approval never holds its lock.
// 任务表串行执行容量检查与进程创建，审批期间不持有任务表锁。
class JobStore {
public:
    void check_capacity();
    std::string start(const ShellDirectory& directory, std::string command, ShellSandbox sandbox);
    std::vector<BackgroundJobInfo> list();
    std::string read(std::string_view id);
    std::string stop(std::string_view id);
    void stop_all();

private:
    struct Entry {
        std::string id;
        std::string command;
        std::unique_ptr<BackgroundProcess> process;
    };
    void require_slot();
    Entry& find(std::string_view id);

    std::mutex mutex_;
    std::vector<Entry> entries_;
    std::size_t next_id_ = 0;
};

} // namespace mint（命名空间结束）
