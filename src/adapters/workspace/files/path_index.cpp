#include "workspace/workspace.h"
#include "glob.h"
#include "paths.h"
#include "core/text.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace mint {
namespace {
namespace fs = std::filesystem;
using namespace workspace_detail;
using Clock = std::chrono::steady_clock;

std::string folded(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return out;
}

struct Candidate {
    std::string path;
    std::string key;

    int score(std::string_view query) const {
        if (query.empty()) return 1;
        const std::string_view value(key);
        if (value.size() < query.size()) return 0;
        if (value == query) return 6;
        const auto slash = value.rfind('/');
        const auto file = slash == value.npos ? value : value.substr(slash + 1);
        if (file == query) return 5;
        if (value.starts_with(query)) return 4;
        if (file.starts_with(query)) return 3;
        if (value.find(query) != value.npos) return 2;
        std::size_t next = 0;
        for (const char c : value)
            if (c == query[next] && ++next == query.size()) return 1;
        return 0;
    }
};

// One immutable bucket per directory. A rule change invalidates the entire affected subtree.
// 每个目录对应一个不可变分组。忽略规则变更时重新扫描受影响的整个子树。
struct Directory {
    fs::file_time_type modified;
    fs::file_time_type ignored;
    GitIgnore rules;
    std::vector<fs::path> children;
    std::vector<Candidate> files;
    std::size_t visited = 0;
};
using Snapshot = std::map<fs::path, std::shared_ptr<const Directory>>;

class Refresh {
public:
    Refresh(const fs::path& root, const Snapshot& prior, const std::atomic<bool>& stop)
        : root_(root), prior_(prior), stop_(stop) {}

    std::shared_ptr<const Snapshot> run() {
        scan(root_, false);
        return std::move(next_);
    }

private:
    void scan(const fs::path& dir, bool inherited_change) {
        if (stop_ || !remaining_ || ancestors_.size() > 32) return;
        std::error_code ec;
        if (!fs::is_directory(fs::symlink_status(dir, ec)) || ec) return;
        const auto stamp = fs::last_write_time(dir, ec);
        if (ec) return;
        const auto ignore = dir / ".gitignore";
        const auto rule_stamp = fs::is_regular_file(fs::symlink_status(ignore, ec))
                                    ? fs::last_write_time(ignore, ec) : fs::file_time_type::min();
        const auto old = prior_.find(dir);
        const bool rules_changed = inherited_change || old == prior_.end() || old->second->ignored != rule_stamp;
        std::shared_ptr<const Directory> bucket;
        if (!rules_changed && old->second->modified == stamp && old->second->visited <= remaining_) {
            bucket = old->second;
            remaining_ -= bucket->visited;
        } else {
            auto fresh = std::make_shared<Directory>();
            fresh->modified = stamp;
            fresh->ignored = rule_stamp;
            fresh->rules = load_gitignore(dir, dir == root_ ? "" : utf8(dir.lexically_relative(root_)));
            ancestors_.push_back(&fresh->rules);
            fs::directory_iterator it(dir, ec), end;
            for (; !ec && it != end && remaining_ && !stop_; it.increment(ec)) {
                --remaining_;
                ++fresh->visited;
                const auto name = utf8(it->path().filename());
                if (!visible(name) || unsafe_display(name) || name.find_first_of(" \t@:") != name.npos) continue;
                std::error_code error;
                const auto type = entry_type(*it, error);
                const bool folder = type == fs::file_type::directory;
                if (error || (folder ? build_directory(name) : type != fs::file_type::regular)) continue;
                const auto rel = utf8(it->path().lexically_relative(root_));
                bool ignored = false;
                for (const auto* rules : ancestors_) ignored = rules->apply(rel, name, folder, ignored);
                if (ignored) continue;
                if (folder) fresh->children.push_back(it->path());
                else if (name.find_last_of(",;)]!?.") != name.size() - 1)
                    fresh->files.push_back({rel, folded(rel)});
            }
            ancestors_.pop_back();
            // An interrupted or partial enumeration must be retried at the next refresh.
            // 中断或未完整枚举的目录应在下次刷新时重试。
            if (ec || it != end) fresh->modified = fs::file_time_type::min();
            bucket = std::move(fresh);
        }
        next_->emplace(dir, bucket);
        ancestors_.push_back(&bucket->rules);
        for (const auto& child : bucket->children) {
            if (stop_ || !remaining_) break;
            scan(child, rules_changed);
        }
        ancestors_.pop_back();
    }

    const fs::path& root_;
    const Snapshot& prior_;
    const std::atomic<bool>& stop_;
    std::shared_ptr<Snapshot> next_ = std::make_shared<Snapshot>();
    std::size_t remaining_ = 65536;
    std::vector<const GitIgnore*> ancestors_;
};

class PathIndex {
public:
    PathIndex(fs::path root, Clock::duration refresh) : root_(std::move(root)), refresh_(refresh) {}
    ~PathIndex() {
        {
            const std::lock_guard lock(mutex_);
            stop_ = true;
        }
        ready_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    std::vector<std::string> complete(std::string_view query, std::size_t limit) {
        if (!limit) return {};
        const auto data = snapshot();
        if (!data) return {};
        if (query.starts_with("./")) query.remove_prefix(2);
        const auto key = folded(query);
        using Match = std::pair<int, std::string_view>;
        const auto better = [&](const Match& a, const Match& b) {
            if (a.first != b.first) return a.first > b.first;
            if (!key.empty() && a.second.size() != b.second.size()) return a.second.size() < b.second.size();
            return a.second < b.second;
        };
        // Score the entire snapshot, retaining only the best requested rows.
        // 对完整快照评分，仅保留请求数量的最佳候选项。
        std::vector<Match> matches;
        for (const auto& [_, dir] : *data) {
            for (const auto& file : dir->files) {
                const int score = file.score(key);
                if (!score) continue;
                const Match match{score, file.path};
                if (matches.size() == limit) {
                    if (!better(match, matches.back())) continue;
                    matches.pop_back();
                }
                matches.insert(std::lower_bound(matches.begin(), matches.end(), match, better), match);
            }
        }
        std::vector<std::string> out;
        for (const auto& item : matches) out.emplace_back(item.second);
        return out;
    }

private:
    std::shared_ptr<const Snapshot> snapshot() {
        std::unique_lock lock(mutex_);
        if (!worker_.joinable()) worker_ = std::thread([this] { update(); });
        if (!requested_ && Clock::now() >= next_refresh_) {
            requested_ = true;
            ready_.notify_all();
        }
        // Bound the initial wait for very small projects. Refreshes never block the editor.
        // 小项目仅在首次加载时短暂等待，后续刷新不阻塞编辑器。
        if (!published_) ready_.wait_for(lock, std::chrono::milliseconds(12), [this] { return !requested_; });
        return published_;
    }

    void update() {
        std::unique_lock lock(mutex_);
        const Snapshot empty;
        while (true) {
            ready_.wait(lock, [this] { return stop_ || requested_; });
            if (stop_) return;
            auto data = published_;
            lock.unlock();
            try {
                data = Refresh(root_, data ? *data : empty, stop_).run();
            } catch (...) {
                // Completion is optional. Keep the last good snapshot on transient filesystem errors.
                // 补全是可选功能，文件系统暂时出错时继续使用最近的有效快照。
            }
            lock.lock();
            published_.swap(data);
            requested_ = false;
            next_refresh_ = Clock::now() + refresh_;
            ready_.notify_all();
            lock.unlock();
            data.reset();
            lock.lock();
        }
    }

    const fs::path root_;
    const Clock::duration refresh_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::shared_ptr<const Snapshot> published_;
    Clock::time_point next_refresh_{};
    bool requested_ = false;
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

} // namespace（匿名命名空间）

Workspace::PathCompleter Workspace::make_path_completer(std::chrono::milliseconds refresh) const {
    auto index = std::make_shared<PathIndex>(root_path(), refresh);
    return [index = std::move(index)](std::string_view query, std::size_t limit) {
        return index->complete(query, limit);
    };
}

} // namespace mint（命名空间结束）
