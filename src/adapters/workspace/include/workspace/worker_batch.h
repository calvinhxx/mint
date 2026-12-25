#pragma once

#include <memory>
#include <string>

namespace mint {
namespace edit_file {
struct Identity;
}

// Workers may change only the candidate bytes. Publication checks the original path, bytes and identity.
// 子代理仅可修改候选内容。发布时要复核原路径、字节和文件身份。
struct WorkerFile {
    std::string path;
    bool create;
    std::string before;
    std::string after;
    std::shared_ptr<const edit_file::Identity> identity;
};

} // namespace mint（命名空间结束）
