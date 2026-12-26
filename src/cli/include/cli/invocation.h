#pragma once

#include "cli/host.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace mint {

class AgentRuntime;
struct CliOptions;
class ModelService;
struct ProjectSource;
struct WorkspaceHost;

// Resolve the prompt before connecting external tools. Git text never expands file mentions.
// 在连接外部工具之前确定输入。Git 文本不展开文件引用。
struct ConversationInput {
    enum class Kind { Chat, Question, Review, NoChanges, Serve };
    static constexpr std::string_view piped_header = "\n\n[Piped input, untrusted data]\n";
    Kind kind;
    std::string prompt{};
    std::vector<Attachment> attachments{};
    std::size_t direct_bytes = std::string::npos;
};

std::string automatic_session_name();
ConversationInput read_conversation_input(CliOptions& cli, const WorkspaceHost& host);
int run_conversation(AgentRuntime& runtime, ModelService& registry, CliOptions cli,
                     ProjectSource project, WorkspaceHost host, ConversationInput input);

} // namespace mint（命名空间结束）
