# Presets pass a toolchain explicitly. Plain CMake builds can opt out of discovery.
# 预设会显式指定工具链。直接运行 CMake 时可以关闭自动检测。
option(MINT_AUTO_VCPKG "Use VCPKG_ROOT when no toolchain was specified" ON)
if(mint_dependencies AND MINT_AUTO_VCPKG
   AND NOT DEFINED CMAKE_TOOLCHAIN_FILE AND NOT DEFINED ENV{CMAKE_TOOLCHAIN_FILE}
   AND NOT "$ENV{VCPKG_ROOT}" STREQUAL "")
    if(EXISTS "${CMAKE_BINARY_DIR}/CMakeCache.txt")
        message(STATUS "Keeping the existing build's toolchain. To use vcpkg, configure a "
                       "new build directory or run cmake --fresh.")
    else()
        message(STATUS "Using vcpkg from VCPKG_ROOT")
        set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
            CACHE FILEPATH "vcpkg toolchain")
    endif()
endif()

# Use normal variables so changing adapters between configurations never accumulates features.
# 使用普通变量，避免在同一构建目录切换适配器时累积特性。
if(NOT VCPKG_MANIFEST_DIR OR VCPKG_MANIFEST_DIR STREQUAL "${CMAKE_CURRENT_SOURCE_DIR}")
    set(VCPKG_MANIFEST_NO_DEFAULT_FEATURES ON)
    list(APPEND VCPKG_MANIFEST_FEATURES ${mint_dependencies})
    list(REMOVE_DUPLICATES VCPKG_MANIFEST_FEATURES)
    if("bundled-curl" IN_LIST VCPKG_MANIFEST_FEATURES)
        set(mint_bundled_curl ON)
    endif()
endif()

# Keep the vcpkg package metadata aligned without requiring vcpkg in embedded builds.
# 让 vcpkg 包元数据与产品版本一致，同时避免嵌入式构建依赖 vcpkg。
function(mint_check_manifest_version)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg.json")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg.json" mint_manifest)
    string(JSON mint_manifest_version GET "${mint_manifest}" version-string)
    if(NOT mint_manifest_version STREQUAL PROJECT_VERSION)
        message(FATAL_ERROR "vcpkg.json version-string (${mint_manifest_version}) must match "
                            "the Mint project version (${PROJECT_VERSION}).")
    endif()
endfunction()
