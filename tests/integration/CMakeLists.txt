add_test(NAME help COMMAND mint --help)
set_tests_properties(help PROPERTIES LABELS "integration;cli")
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND mint_system_curl)
    find_program(MINT_OTOOL otool)
    if(MINT_OTOOL)
        add_test(NAME system_curl COMMAND "${MINT_OTOOL}" -L $<TARGET_FILE:mint>)
        set_tests_properties(system_curl PROPERTIES LABELS "integration;transport"
                            PASS_REGULAR_EXPRESSION "/usr/lib/libcurl[.].*dylib")
    endif()
endif()

if(NOT Python3_Interpreter_FOUND)
    return()
endif()

# The file stem is the stable CTest name. Keep existing labels when a scenario moves.
# 文件名去除后缀后即为稳定的 CTest 名称。移动场景时保留已有标签。
function(mint_integration group)
    cmake_parse_arguments(TEST "" "TIMEOUT;LABEL" "ARGS" ${ARGN})
    if(NOT TEST_TIMEOUT)
        set(TEST_TIMEOUT 60)
    endif()
    set(labels integration ${group} ${TEST_LABEL})
    foreach(name IN LISTS TEST_UNPARSED_ARGUMENTS)
        if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${group}/${name}_test.py")
            message(FATAL_ERROR "Missing integration test ${group}/${name}_test.py")
        endif()
        # Ignore PYTHONOPTIMIZE so the interpreter always evaluates test assertions.
        # 忽略 PYTHONOPTIMIZE，确保解释器始终执行测试断言。
        add_test(NAME ${name}
            COMMAND "${Python3_EXECUTABLE}" -E -B -m "${group}.${name}_test" $<TARGET_FILE:mint> ${TEST_ARGS}
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
        set_tests_properties(${name} PROPERTIES LABELS "${labels}" TIMEOUT ${TEST_TIMEOUT})
    endforeach()
endfunction()

mint_integration(cli cli json_cli output_schema_cli skills_cli logging_cli mentions_cli user_config_cli)
mint_integration(cli serve_cli web_input web_search)
mint_integration(cli build_info ARGS "${PROJECT_VERSION}" "revision=${MINT_BUILD_REVISION}"
    "$<BOOL:${MINT_HAS_EDIT}>" "$<BOOL:${MINT_HAS_SHELL}>")
mint_integration(agent budget plan_cli task_progress parallel_cli delegate_cli delegate_budget parallel_delegation)
mint_integration(workspace checks)
mint_integration(context context long_context semantic_summary project_context scoped_instructions LABEL agent)
mint_integration(models doctor discovery registry LABEL cli)
mint_integration(session sessions)
mint_integration(providers provider_cli provider_budget compatible chat_completions
    anthropic_cli anthropic_mixed parallel_mixed gemini_cli)
mint_integration(servers mcp_http_cli LABEL mcp TIMEOUT 40)
if(MINT_HAS_SHELL)
    mint_integration(workspace shell_cli verification_cli task_execution review_cli spill_jobs_cli hooks_cli TIMEOUT 40)
    mint_integration(servers mcp_cli LABEL mcp TIMEOUT 40)
    mint_integration(servers lsp_cli LABEL lsp TIMEOUT 40)
endif()
if(UNIX)
    mint_integration(agent run_budget TIMEOUT 30)
    mint_integration(workspace edit_cli scoped_edit TIMEOUT 40)
    mint_integration(checkpoints checkpoint_cli LABEL workspace TIMEOUT 40)
    mint_integration(checkpoints checkpoint_resume checkpoint_crash undo_resume selective_undo
        cross_checkpoint_undo hunk_undo LABEL workspace)
    mint_integration(cli interactive editor trace web_permissions web_search_permissions TIMEOUT 30)
    mint_integration(context instructions summary_controls context_compact LABEL cli TIMEOUT 30)
    mint_integration(session session_lifecycle LABEL cli TIMEOUT 30)
    mint_integration(models model picker reasoning LABEL cli TIMEOUT 30)
    mint_integration(providers anthropic_stream chat_stream gemini_stream TIMEOUT 40)
endif()
find_program(MINT_OPENSSL_CLI openssl)
if(MINT_OPENSSL_CLI)
    mint_integration(providers tls TIMEOUT 30 ARGS "${MINT_OPENSSL_CLI}")
endif()
