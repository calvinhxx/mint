mint_add_library(mint_workspace
    workspace.cpp
    context/agents.cpp
    context/attachments.cpp
    context/custom_commands.cpp
    context/frontmatter.cpp
    context/mentions.cpp
    context/project_instructions.cpp
    context/skills.cpp
    context/verification.cpp
    editing/checkpoint_diff.cpp
    editing/checkpoint_recovery.cpp
    editing/checkpoint_undo.cpp
    editing/edit.cpp
    editing/edit_history.cpp
    editing/hunk_merge.cpp
    editing/hunk_undo.cpp
    editing/worker_batch.cpp
    editing/worker_drafts.cpp
    editing/worker_merge.cpp
    files/glob.cpp
    files/path_index.cpp
    files/paths.cpp
    files/search.cpp
    files/text_file.cpp
    process/spill_store.cpp
)
target_include_directories(mint_workspace PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(mint_workspace PUBLIC mint_core mint_checkpoints PRIVATE mint_platform)

if(WIN32)
    target_sources(mint_workspace PRIVATE editing/edit_file_windows.cpp)
    target_compile_definitions(mint_workspace PRIVATE MINT_SHELL_NAME="Windows PowerShell")
else()
    target_sources(mint_workspace PRIVATE editing/edit_file.cpp)
    target_compile_definitions(mint_workspace PRIVATE MINT_SHELL_NAME="/bin/sh")
endif()

# Platforms without the spawn operations can still read files and review edits.
# 未提供进程启动接口的平台仍可读取文件和审核编辑。
if(MINT_HAS_SHELL)
    target_sources(mint_workspace PRIVATE
        process/command.cpp
        process/git_review.cpp
        process/job_store.cpp
        process/process_output.cpp
    )
    if(WIN32)
        target_sources(mint_workspace PRIVATE process/shell_process_windows.cpp)
    else()
        target_sources(mint_workspace PRIVATE process/shell_process.cpp)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_sources(mint_workspace PRIVATE process/sandbox_linux.cpp)
        endif()
    endif()
else()
    target_sources(mint_workspace PRIVATE process/command_stub.cpp)
    target_compile_definitions(mint_workspace PRIVATE MINT_NO_SHELL)
    message(STATUS "Building Mint without shell execution")
endif()
