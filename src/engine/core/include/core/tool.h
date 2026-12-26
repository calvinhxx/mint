#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace mint {

struct ToolArray;
struct ToolObject;

// Value-semantic indirection keeps ToolValue recursive without leaking JSON types into core.
// 值语义间接包装让 ToolValue 支持递归结构，同时避免向核心层泄露 JSON 类型。
template <typename T>
class ToolBox {
public:
    ToolBox();
    explicit ToolBox(T value);
    ToolBox(const ToolBox& other);
    ToolBox(ToolBox&&) noexcept = default;
    ToolBox& operator=(const ToolBox& other);
    ToolBox& operator=(ToolBox&&) noexcept = default;
    ~ToolBox() = default;

    T& operator*() noexcept { return *value_; }
    const T& operator*() const noexcept { return *value_; }
    T* operator->() noexcept { return value_.get(); }
    const T* operator->() const noexcept { return value_.get(); }
    T* get() noexcept { return value_.get(); }
    const T* get() const noexcept { return value_.get(); }
    bool operator==(const ToolBox& other) const;

private:
    std::unique_ptr<T> value_;
};

// Null selects the default. Represent unsupported values as monostate
// so validation can reject a single call without losing the rest of the batch.
// null 表示使用默认值。不支持的值用 monostate 表示，
// 这样校验失败时只拒绝当前调用，同批其他调用仍可执行。
using ToolValue = std::variant<std::monostate, std::nullptr_t, std::string, std::int64_t, double, bool,
                               ToolBox<ToolArray>, ToolBox<ToolObject>>;
using ToolArguments = std::map<std::string, ToolValue>;

struct ToolArray {
    std::vector<ToolValue> items;
    bool operator==(const ToolArray&) const = default;
};

struct ToolObject {
    std::map<std::string, ToolValue> fields;
    bool operator==(const ToolObject&) const = default;
};

template <typename T>
ToolBox<T>::ToolBox() : value_(std::make_unique<T>()) {}

template <typename T>
ToolBox<T>::ToolBox(T value) : value_(std::make_unique<T>(std::move(value))) {}

template <typename T>
ToolBox<T>::ToolBox(const ToolBox& other)
    : value_(other.value_ ? std::make_unique<T>(*other.value_) : nullptr) {}

template <typename T>
ToolBox<T>& ToolBox<T>::operator=(const ToolBox& other) {
    if (this != &other) value_ = other.value_ ? std::make_unique<T>(*other.value_) : nullptr;
    return *this;
}

template <typename T>
bool ToolBox<T>::operator==(const ToolBox& other) const {
    if (!value_ || !other.value_) return !value_ && !other.value_;
    return *value_ == *other.value_;
}

enum class ParameterType { String, Integer, Number, Boolean, Array, Object };

struct IntegerRange {
    std::int64_t min;
    std::int64_t max;
};

struct NumberRange {
    double min;
    double max;
};

struct Parameter {
    std::string name;
    ParameterType type;
    std::string description;
    std::optional<ToolValue> fallback = std::nullopt;
    std::optional<IntegerRange> range = std::nullopt;
    std::vector<std::string> allowed_values = {};
    std::optional<std::size_t> min_items = std::nullopt;
    std::optional<std::size_t> max_items = std::nullopt;
    std::shared_ptr<const Parameter> items = nullptr;
    std::vector<Parameter> properties = {};
    // Free-text fields can opt into a single spelling for validation, reuse and execution.
    // 自由文本字段可选择统一空白，以便校验、复用和执行时使用相同的内容。
    bool collapse_spaces = false;
    std::optional<NumberRange> number_range = std::nullopt;
};

enum class ToolAccess { ReadOnly, Write, Execute };

// A tool may declare a workspace target in its "path" argument.
// 工具可声明其 path 参数指向工作区中的目标。
enum class ToolPath { None, Existing, Create, Move };

struct ToolSpec {
    std::string name;
    std::string description;
    std::vector<Parameter> parameters;
    // Opt in only if repeated calls within one turn can share their first result.
    // 只有同一轮内可复用首次结果的工具才应启用此选项。
    bool reusable = false;
    ToolAccess access = ToolAccess::ReadOnly;
    // Only opt in for read handlers that can safely share the same callable across threads.
    // 仅允许多个线程可安全共享的只读处理函数启用并发。
    bool parallel = false;
    // A child can use only explicitly granted read handlers.
    // 子代理只能使用明确授权的只读处理函数。
    bool delegatable = false;
    ToolPath target = ToolPath::None;
};

struct ToolCall {
    // Model calls require a unique ID. The host's completion check has no provider ID.
    // 模型调用必须有唯一编号，宿主的验收检查不使用服务商调用编号。
    std::string id;
    std::string name;
    ToolArguments arguments;
};

// Only a process that actually exited can supply a nonzero status. Denials and timeouts cannot.
// 只有实际退出的进程才可提供非零退出码，拒绝执行和超时均不适用。
struct CommandFailed : std::runtime_error {
    CommandFailed(int code, const std::string& message) : std::runtime_error(message), exit_code(code) {}
    int exit_code;
};

// The file has changed. Further actions must wait for the user to inspect it.
// 文件已改动，必须等待用户核查后才能继续操作。
struct PublicationUncertain : std::runtime_error {
    PublicationUncertain()
        : std::runtime_error("File changed, but publication could not be verified or synced. Do not retry.") {}
};

struct ToolResult {
    std::string call_id;
    std::string output;
    bool failed = false;
    bool reused = false;
    // Keep the original ID for local context tracking, separate from the sanitized hint.
    // 保留原始 ID 以便在本地跟踪上下文，将其与过滤后的复用提示分开。
    std::string reused_from{};
    // Local trace only. A skipped handler has no duration, even when a cache hit succeeds.
    // 仅用于本地跟踪。未运行的处理函数没有耗时，即使缓存命中成功也是如此。
    std::optional<std::chrono::microseconds> duration{};
    std::optional<int> failed_exit_code{};
    bool publication_uncertain = false;
};

} // namespace mint（命名空间结束）
