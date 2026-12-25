#pragma once

#include "workspace/workspace.h"
#include "workspace/worker_batch.h"

#include <map>
#include <mutex>
#include <utility>

namespace mint {

// Pin one file version on first access. Each worker reads its own variant over that shared base.
// 首次访问时固定文件版本。各子代理在共享基线之上只读取自己的修改。
class WorkerDrafts {
public:
    explicit WorkerDrafts(Workspace workspace) : workspace_(std::move(workspace)) {}
    using Cancelled = std::function<bool()>;
    std::string read(std::size_t id, const std::string& path, std::size_t offset,
                     std::size_t limit, const Cancelled& cancelled);
    std::string stage(std::size_t id, const EditRequest& request, const Cancelled& cancelled);
    std::string stage(std::size_t id, const MultiEditRequest& request, const Cancelled& cancelled);
    bool created(std::size_t id, std::string_view path) const;
    std::vector<std::string> paths(std::size_t id) const;
    std::vector<WorkerFile> merge(const Cancelled& cancelled) const;

private:
    struct File {
        WorkerFile base;
        std::map<std::size_t, std::string> versions;
    };
    File& load(const std::string& path, bool create, const Cancelled& cancelled);
    std::string view(const File& file, std::size_t id, bool create = false) const;
    std::string replace(File& file, std::size_t id, EditPlan plan);
    Workspace workspace_;
    mutable std::mutex mutex_;
    std::map<std::string, File> files_;
    std::size_t bytes_ = 0;
};

} // namespace mint（命名空间结束）
