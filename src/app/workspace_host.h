#pragma once

#include "cli/host.h"
#include "providers/output_schema.h"

#include <filesystem>

namespace mint {
struct CliOptions;
struct ResolvedConfig;
class Workspace;
struct VerificationCheck;
struct WorkspaceApprovals;
}

namespace mint::app {

WorkspaceHost workspace_host(Workspace workspace, const std::filesystem::path& root,
                             const CliOptions& cli, const WorkspaceApprovals& approvals,
                             const ResolvedConfig& resolved, std::optional<OutputSchema> schema);
GitReviewSnapshot review_snapshot(const Workspace& workspace, std::string_view base,
                                  const WorkspaceHost::Cancelled& cancelled);
std::string list_skills(const std::filesystem::path& root, const std::vector<std::string>& active);
std::string list_agents(const std::filesystem::path& root, std::string_view active);
std::string list_sessions(const std::filesystem::path& root);
std::string shell_diagnostics();
std::vector<std::string> verification_labels(const std::vector<VerificationCheck>& checks);

} // namespace mint::app（命名空间结束）
