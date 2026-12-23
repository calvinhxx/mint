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
mint_integration(models doctor discovery registry LABEL cli)
mint_integration(providers provider_cli provider_budget compatible chat_completions
    anthropic_cli anthropic_mixed parallel_mixed gemini_cli)
if(UNIX)
    mint_integration(cli interactive editor trace web_permissions web_search_permissions TIMEOUT 30)
    mint_integration(models model picker reasoning LABEL cli TIMEOUT 30)
    mint_integration(providers anthropic_stream chat_stream gemini_stream TIMEOUT 40)
endif()
find_program(MINT_OPENSSL_CLI openssl)
if(MINT_OPENSSL_CLI)
    mint_integration(providers tls TIMEOUT 30 ARGS "${MINT_OPENSSL_CLI}")
endif()
