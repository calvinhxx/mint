cmake_minimum_required(VERSION 3.20)

set(mint_standalone OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(mint_standalone ON)
endif()

project(mint VERSION 0.1.0 LANGUAGES CXX)

include(cmake/MintTargets.cmake)
include(cmake/MintFeatures.cmake)

# A parent project may already supply these targets, including through add_subdirectory().
# 宿主项目也可以提前提供这些目标，包括通过 add_subdirectory() 引入的目标。
if(NOT TARGET Threads::Threads)
    find_package(Threads REQUIRED)
endif()

add_subdirectory(src)
if(mint_standalone)
    include(CTest)
    if(BUILD_TESTING)
        add_subdirectory(tests)
    endif()
endif()
