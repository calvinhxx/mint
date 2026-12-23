mint_add_library(mint_agent
    agent.cpp
    turn_builder.cpp
    tool_dispatch.cpp
    backend.cpp
    progress.cpp
    project_context.cpp
    read_batch.cpp
    subagent.cpp
    task_board.cpp
    verification.cpp
)
target_link_libraries(mint_agent PUBLIC mint_tools)
