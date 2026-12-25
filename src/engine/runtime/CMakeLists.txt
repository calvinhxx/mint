mint_add_library(mint_runtime
    agent_runtime.cpp
    compaction.cpp
    event_bus.cpp
    execution_trace.cpp
    monitor.cpp
    semantic_summary.cpp
    session_lifecycle.cpp
    task_recovery.cpp
)
target_link_libraries(mint_runtime PUBLIC mint_agent mint_inference mint_session_api)
