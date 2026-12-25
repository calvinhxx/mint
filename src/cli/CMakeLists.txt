set(MINT_BUILD_REVISION "" CACHE STRING "Optional Git commit ID for an identified Mint build")
if(NOT MINT_BUILD_REVISION STREQUAL "")
    string(LENGTH "${MINT_BUILD_REVISION}" revision_length)
    if(NOT MINT_BUILD_REVISION MATCHES "^[0-9a-fA-F]+$" OR revision_length LESS 7 OR revision_length GREATER 64)
        message(FATAL_ERROR "MINT_BUILD_REVISION must be a Git commit ID (7 to 64 hexadecimal digits).")
    endif()
endif()
configure_file(build_info.h.in generated/build_info.h @ONLY)

mint_add_library(mint_cli
    conversation.cpp
    diagnostics.cpp
    invocation.cpp
    prompt_urls.cpp
    web.cpp
    repl.cpp
    serve.cpp
    turn.cpp
    commands/checkpoint_args.cpp
    commands/cli_options.cpp
    commands/context_commands.cpp
    commands/dispatch.cpp
    commands/registry.cpp
    commands/timeline.cpp
    commands/preview.cpp
    commands/model_commands.cpp
    commands/reasoning.cpp
    commands/project_context.cpp
    commands/session_commands.cpp
    commands/task_commands.cpp
    commands/workspace_commands.cpp
    input/input_editor.cpp
    input/model_picker.cpp
    input/picker_view.cpp
    input/prompt.cpp
    output/budget.cpp
    output/catalog.cpp
    output/display.cpp
    output/help.cpp
    output/json_events.cpp
    output/log_bridge.cpp
    output/markdown.cpp
    output/session.cpp
    output/spinner.cpp
    output/trace.cpp
    output/usage.cpp
    terminal/console.cpp
    terminal/screen.cpp
    terminal/terminal_input.cpp
)
if(WIN32)
    target_sources(mint_cli PRIVATE terminal/console_windows.cpp terminal/terminal_windows.cpp
                                    terminal/turn_input_windows.cpp)
else()
    target_sources(mint_cli PRIVATE terminal/console_posix.cpp terminal/terminal_posix.cpp)
endif()
target_include_directories(mint_cli PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/generated")
set_source_files_properties(diagnostics.cpp PROPERTIES COMPILE_DEFINITIONS "MINT_BUILD_CONFIG=\"$<CONFIG>\"")
target_link_libraries(mint_cli PUBLIC mint_runtime mint_protocol PRIVATE mint_logging)
