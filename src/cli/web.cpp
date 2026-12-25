#include "cli/conversation.h"
#include "cli/console.h"
#include "cli/prompt_urls.h"
#include "cli/web.h"
#include "runtime/agent_runtime.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mint {

std::string WebAccess::mode_name() const {
    switch (mode_) {
    case Mode::On: return "on";
    case Mode::Off: return "off";
    case Mode::Auto: return "auto";
    case Mode::Ask: return "ask";
    }
    return "off";
}

std::string WebAccess::status() const {
    std::string label = "web=" + mode_name();
    if (!granted_.empty()) label += " (" + std::to_string(granted_.size()) + " granted)";
    return label;
}

void WebAccess::reset(bool session) {
    declined_.clear();
    searches_.clear();
    followup_room_ = false;
    if (session) {
        granted_.clear();
        search_grants_.clear();
    }
}

std::string WebAccess::search_usage() const {
    if (!can_search()) return "Web search  disabled\n";
    return "Web search  " + std::to_string(last_searches_) + "/" + std::to_string(search_limit_) +
           " last turn  (Exa)\n";
}

void WebAccess::reserve_search(const std::string& query) {
    if (!can_search() || searches_.size() >= search_limit_)
        throw std::runtime_error("Web search limit reached. Use the available evidence.");
    if (!followup_room_)
        throw std::runtime_error("Web search skipped. No budget for another model response.");
    if (searches_.contains(query))
        throw std::runtime_error("Already searched this query. Use the earlier evidence.");
    if (prompt_model() && !search_grants_.contains(query)) {
        // Search permission never authorizes a URL returned by the search, or the reverse.
        // 搜索授权不涵盖结果中的网址，网址授权也不包含搜索权限。
        const auto key = "search:" + query;
        if (declined_.contains(key)) throw std::runtime_error("Search already declined.");
        const auto preview = "  Exa (mcp.exa.ai)  " + query + "\n  " +
            std::to_string(search_limit_ - searches_.size()) + " searches left this turn.\n"
            "y = once, a = this exact query for this session, Enter = deny.\n";
        const auto decision = console::confirm_decision(console::Approval::Search, preview,
                                                         console::TurnInterrupt::cancelled);
        using Choice = console::ApprovalDecision::Choice;
        if (decision.choice == Choice::AllowSession) search_grants_.insert(query);
        else if (decision.choice != Choice::AllowOnce) {
            declined_.insert(key);
            throw std::runtime_error("Web search declined. Do not retry.");
        }
    }
    // A failed or interrupted transfer may already have reached the service.
    // 传输失败或被中断时，服务端可能已经收到了请求。
    searches_.insert(query);
}

bool WebAccess::approve_input(std::span<const std::string> targets) {
    if (mode_ == Mode::Off)
        throw std::runtime_error("Web access is off. Wrap literal URLs in backticks or change web.mode.");
    if (mode_ != Mode::Ask) return true;
    if (!interactive_)
        throw std::runtime_error("web.mode=ask needs an interactive terminal. Use auto for links in prompts.");
    return confirm(targets, false);
}

bool WebAccess::approve_model(const std::string& target) {
    if (!prompt_model() || declined_.contains(target)) return false;
    if (confirm({&target, 1}, true)) return true;
    // A repeated request for a denied destination cannot prompt again during this turn.
    // 本轮内重复请求已拒绝的目标地址时，不再次弹出授权提示。
    declined_.insert(target);
    return false;
}

bool WebAccess::confirm(std::span<const std::string> targets, bool from_model) {
    std::string preview;
    for (const auto& target : targets) {
        if (granted_.contains(target)) continue;
        preview += from_model ? "  Model request  " : "  Input link  ";
        preview += target + "\n";
    }
    if (preview.empty()) return true;
    preview += "Send excerpts to the model. y = once, a = allow these URLs for this session, ";
    preview += from_model ? "Enter = deny this fetch.\n" : "Enter = cancel without inference.\n";
    const auto decision = console::confirm_decision(console::Approval::Web, preview,
                                                     console::TurnInterrupt::cancelled);
    using Choice = console::ApprovalDecision::Choice;
    if (decision.choice == Choice::AllowSession) {
        granted_.insert(targets.begin(), targets.end());
        return true;
    }
    return decision.choice == Choice::AllowOnce;
}

std::string Conversation::web_status() const {
    return host_.permissions.web ? host_.permissions.web->status() : "web=off";
}

void Conversation::prepare_links(std::string_view prompt, TurnOptions& options) {
    const auto links = prompt_urls(prompt);
    if (links.empty()) return;
    if (!host_.permissions.web || !host_.permissions.prepare_web_read)
        throw std::runtime_error("Web access is unavailable in this build.");

    // Validate and deduplicate all destinations before any transfer or approval.
    // 传输和审批前，先校验全部实际目标地址并去重。
    std::vector<std::string> targets;
    for (const auto& link : links) {
        auto input = host_.permissions.prepare_web_read(link);
        const auto& target = std::get<std::string>(input.call.arguments.at("url"));
        if (std::ranges::find(targets, target) != targets.end()) continue;
        targets.push_back(target);
        options.input_reads.push_back(std::move(input));
    }
    if (!host_.permissions.web->approve_input(targets)) throw std::runtime_error("Web access declined.");
}

} // namespace mint（命名空间结束）
