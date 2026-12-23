#pragma once

#include <cstddef>
#include <set>
#include <span>
#include <string>

namespace mint {

// Both prompt reads and model requests use the same exact, session-local destinations.
// 提问和模型请求共用当前会话中已批准的精确目标地址。
class WebAccess {
public:
    enum class Mode { Auto, Ask, Off, On };

    WebAccess(Mode mode, bool interactive, std::size_t search_limit)
        : mode_(mode), interactive_(interactive), search_limit_(search_limit) {}
    Mode mode() const { return mode_; }
    std::string mode_name() const;
    std::size_t grants() const { return granted_.size(); }
    bool prompt_model() const { return interactive_ && (mode_ == Mode::Auto || mode_ == Mode::Ask); }
    std::string status() const;
    void reset(bool session);
    bool approve_input(std::span<const std::string> targets);
    bool approve_model(const std::string& target);
    bool can_search() const { return search_limit_ && (mode_ == Mode::On || prompt_model()); }
    std::size_t search_limit() const { return search_limit_; }
    std::size_t search_grants() const { return search_grants_.size(); }
    void set_followup_room(bool available) { followup_room_ = available; }
    void finish_turn() { last_searches_ = searches_.size(); }
    std::string search_usage() const;
    void reserve_search(const std::string& query);

private:
    bool confirm(std::span<const std::string> targets, bool from_model);

    Mode mode_;
    bool interactive_;
    std::set<std::string> granted_;
    std::set<std::string> declined_;
    std::size_t search_limit_;
    std::size_t last_searches_ = 0;
    bool followup_room_ = false;
    std::set<std::string> searches_;
    std::set<std::string> search_grants_;
};

} // namespace mint（命名空间结束）
