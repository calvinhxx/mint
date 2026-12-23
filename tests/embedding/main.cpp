#include "core/session.h"

#if __has_include("checkpoints/checkpoints.h") || __has_include("session_api/session_repository.h") || \
    __has_include("workspace_tools/workspace_tools.h") || __has_include("inference/context_policy.h")
#error "Unexpected checkpoint, storage, workspace adapter or inference dependency in mint_core"
#endif

#if __has_include("adapters/workspace/editing/edit_file.h") || __has_include("editing/edit_file.h") || \
    __has_include("workspace/workspace.h") || __has_include("inference/model_catalog.h") || \
    __has_include("transport/http.h") || __has_include("agent/agent.h") || __has_include("inference/provider.h") || \
    __has_include("platform/paths.h") || __has_include("cli/console.h") || __has_include("session/session_store.h")
#error "mint_core leaked another module's headers"
#endif

int main() {
    mint::Session session;
    session.remember("question", "answer");
    return session.history().size() == 2 ? 0 : 1;
}
