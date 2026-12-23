cmake_minimum_required(VERSION 3.20)
project(MintHost LANGUAGES CXX)

# Enabling the host's tests must not add Mint's tests or require CLI dependencies.
# 启用宿主的测试时不应注册 Mint 的测试，也不应要求提供 CLI 依赖。
set(BUILD_TESTING ON)
add_subdirectory(../.. mint-build EXCLUDE_FROM_ALL)
if(TARGET mint OR TARGET mint_logging OR TARGET mint_providers OR TARGET mint_session
   OR TARGET mint_mcp OR TARGET mint_lsp OR TARGET mint_stdio OR TARGET agent_test)
    message(FATAL_ERROR "Embedding Mint unexpectedly enabled CLI dependencies or tests")
endif()

add_executable(core_host main.cpp)
target_link_libraries(core_host PRIVATE mint_core)

add_executable(runtime_host runtime.cpp)
target_link_libraries(runtime_host PRIVATE mint_runtime)

add_executable(backend_host backend.cpp)
target_link_libraries(backend_host PRIVATE mint_runtime)
