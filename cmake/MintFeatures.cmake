# Share the same build decisions between workspace tools, CLI diagnostics and tests.
# 工作区工具、命令行诊断和测试共用同一组构建能力判定。
if(WIN32)
    set(MINT_HAS_EDIT OFF)
else()
    set(MINT_HAS_EDIT ON)
endif()

if(CMAKE_SYSTEM_NAME MATCHES "^(Darwin|Linux)$")
    include(CheckCXXSourceCompiles)
    check_cxx_source_compiles("
        #include <spawn.h>
        int main() {
            posix_spawn_file_actions_t actions;
            return posix_spawn_file_actions_addfchdir_np(&actions, 0) + POSIX_SPAWN_SETSID;
        }" MINT_HAS_SHELL)
else()
    set(MINT_HAS_SHELL OFF)
endif()

if(MINT_HAS_SHELL AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(CheckCXXSymbolExists)
    check_cxx_symbol_exists(posix_spawn_file_actions_addclosefrom_np "spawn.h" MINT_HAS_SPAWN_CLOSEFROM)
endif()
