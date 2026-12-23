#pragma once

#include "common/api.h"
#include "inference/provider.h"

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

struct ExcerptCandidate {
    std::size_t index;
    std::size_t block;
    const std::string& id;
};

// Protocol-specific wire serialization contract used by ContextWindow.
// ContextWindow 使用的按协议线格式编解码接口。
class WireCodec {
public:
    virtual ~WireCodec() = default;

    virtual Api api() const noexcept = 0;
    virtual const char* messages_field() const noexcept { return api_messages_field(api()); }
    virtual const char* max_tokens_field() const noexcept { return api_max_tokens_field(api()); }
    virtual bool needs_candidate_finalize() const noexcept { return false; }

    virtual nlohmann::json text_message(std::string_view role, std::string_view text) const;
    virtual nlohmann::json user_message(std::string_view text, const std::vector<Attachment>& attachments) const;
    virtual nlohmann::json& message_text(nlohmann::json& message) const;
    virtual nlohmann::json omitted_notice() const;
    virtual nlohmann::json system_message(std::string_view instructions) const;
    virtual nlohmann::json project_prefix(const Turn& turn) const = 0;
    virtual void prepend_project(nlohmann::json& input, nlohmann::json prefix) const;

    virtual nlohmann::json parse_replay(std::string_view raw) const;
    virtual void append_replay(nlohmann::json& input, const nlohmann::json& replay) const;
    virtual void append_step_results(nlohmann::json& input, const nlohmann::json& replay, const Step& step,
                                     const std::map<std::string, std::string>& excerpts,
                                     const std::set<std::string_view>& pinned, bool is_last,
                                     std::size_t min_excerpt_bytes,
                                     std::vector<ExcerptCandidate>& candidates) const = 0;
    virtual nlohmann::json& result_text(nlohmann::json& item, std::size_t block) const = 0;
    virtual nlohmann::json& output_limit_field(nlohmann::json& body) const;
    virtual void adjust_output_limit(nlohmann::json& /*body*/, std::uint64_t /*cap*/) const {}

    virtual bool allows_prefix_change(const std::string& key, const nlohmann::json& previous,
                                      const nlohmann::json& next, bool next_present, bool answer_only) const;
    virtual bool allows_extra_prefix_key(const std::string& key, bool answer_only) const;
    virtual bool finalize_messages(nlohmann::json& input, const nlohmann::json& system_msg) const;
};

// Shared helpers for per-protocol WireCodec implementations.
// 各协议 WireCodec 实现复用的辅助函数。
std::string format_project_guidance(const Turn& turn);
nlohmann::json block_project_prefix(const Turn& turn, const char* block_type);
bool normalize_adjacent_messages(nlohmann::json& input, const WireCodec& codec);

} // namespace mint（命名空间结束）
