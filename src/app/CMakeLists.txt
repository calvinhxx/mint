add_executable(mint
    main.cpp
    application.cpp
    permissions.cpp
    tools.cpp
    workspace_host.cpp
)
mint_production_target(mint)
target_link_libraries(mint PRIVATE
    mint_cli mint_protocol mint_runtime mint_agent mint_logging mint_providers mint_settings
    mint_workspace_tools mint_workspace mint_session mint_mcp mint_lsp
)
set_target_properties(mint PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
if(MINGW)
    target_link_options(mint PRIVATE -municode)
endif()
