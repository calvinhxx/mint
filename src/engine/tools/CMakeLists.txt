mint_add_library(mint_tools
    read_scheduler.cpp
    tool_schema.cpp
    tool_registry.cpp
)
target_link_libraries(mint_tools PUBLIC mint_core)
