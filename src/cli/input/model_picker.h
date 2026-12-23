#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct CatalogEntry;
struct ModelCatalog;
class TerminalInput;

// Filtering never changes the source index. Model rows additionally borrow a catalog entry.
// 过滤不改变源下标。模型行还借用目录中的条目。
class SearchPicker {
public:
    struct Row {
        const CatalogEntry* entry;
        std::size_t group;
        std::size_t extra = 0;
        bool expanded = false;
        bool child = false;
    };

    explicit SearchPicker(std::span<const std::string> labels, std::size_t initial = 0);
    void append(std::string_view text);
    void backspace();
    void clear();
    void move(int delta);
    void home() { cursor_ = 0; }
    void end() { cursor_ = rows_.empty() ? 0 : rows_.size() - 1; }
    virtual void expand(bool) {}
    virtual ~SearchPicker() = default;

    const std::vector<Row>& rows() const { return rows_; }
    const CatalogEntry* selected() const { return rows_.empty() ? nullptr : rows_[cursor_].entry; }
    std::size_t cursor() const { return cursor_; }
    std::string_view query() const { return query_; }
    std::string_view current() const { return current_; }
    const std::string& label(const Row& row) const { return labels_[row.group]; }
    bool flat() const { return !labels_.empty(); }

protected:
    SearchPicker() = default;
    void rebuild();
    virtual void filter(std::string_view query);
    std::vector<Row> rows_;
    std::size_t cursor_ = 0;
    std::string current_;

private:
    std::span<const std::string> labels_;
    std::size_t initial_ = 0;
    std::string query_;
};

class ModelPicker final : public SearchPicker {
public:
    using Entries = std::vector<const CatalogEntry*>;
    ModelPicker(const Entries& entries, std::string_view current);
    void expand(bool open) override;

private:
    struct Group {
        std::string_view name;
        Entries members;
        bool expanded = false;
    };
    void filter(std::string_view query) override;
    std::vector<Group> groups_;
};

std::string pick_model(const ModelCatalog* catalog, const std::string& current);
std::optional<std::size_t> pick_history(TerminalInput& terminal, const std::vector<std::string>& labels,
                                         std::string_view query);

} // namespace mint（命名空间结束）
