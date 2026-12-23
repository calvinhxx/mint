cmake_minimum_required(VERSION 3.20)

set(mint_standalone OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(mint_standalone ON)
endif()

# The toolchain consumes the selected features on the first project() call.
# 工具链在首次调用 project() 时读取选定的依赖特性。
include(cmake/MintOptions.cmake)
if(mint_standalone)
    include(cmake/MintVcpkg.cmake)
endif()

project(mint VERSION 0.1.0 LANGUAGES CXX)
if(mint_standalone AND MINT_BUILD_CLI)
    mint_check_manifest_version()
endif()

include(cmake/MintTargets.cmake)
include(cmake/MintFeatures.cmake)

# A parent project may already supply these targets, including through add_subdirectory().
# 宿主项目也可以提前提供这些目标，包括通过 add_subdirectory() 引入的目标。
if(NOT TARGET Threads::Threads)
    find_package(Threads REQUIRED)
endif()
if("json" IN_LIST mint_dependencies AND NOT TARGET nlohmann_json::nlohmann_json)
    find_package(nlohmann_json CONFIG REQUIRED)
endif()
set(mint_system_curl OFF)
if("http" IN_LIST mint_dependencies AND NOT TARGET CURL::libcurl)
    include(cmake/MintCurl.cmake)
    mint_find_curl()
endif()
if("logging" IN_LIST mint_dependencies AND NOT TARGET spdlog::spdlog)
    find_package(spdlog CONFIG REQUIRED)
endif()

add_subdirectory(src)
if(mint_standalone)
    if(TARGET mint)
        include(cmake/MintPackage.cmake)
    endif()
    include(CTest)
    if(BUILD_TESTING)
        add_subdirectory(tests)
    endif()
endif()
