# Prefer the system libcurl to keep OpenSSL out of the executable.
# Scope search settings to this function so they only affect curl.
# 优先使用系统 libcurl，避免将 OpenSSL 静态链接进可执行文件。
# 只在此函数中调整查找设置，避免影响其他依赖。
function(mint_find_curl)
    if(mint_bundled_curl OR NOT CMAKE_SYSTEM_NAME MATCHES "^(Darwin|Linux)$")
        if(APPLE AND mint_bundled_curl)
            find_package(CURL 7.63 CONFIG REQUIRED COMPONENTS HTTPS AppleSecTrust)
        else()
            find_package(CURL 7.63 REQUIRED)
        endif()
        return()
    endif()

    set(CURL_NO_CURL_CMAKE ON)
    set(CMAKE_DISABLE_FIND_PACKAGE_PkgConfig TRUE)
    if(APPLE)
        set(sdk "${CMAKE_OSX_SYSROOT}")
        if(NOT IS_ABSOLUTE "${sdk}")
            if(NOT sdk)
                set(sdk macosx)
            endif()
            execute_process(COMMAND xcrun --sdk "${sdk}" --show-sdk-path
                            OUTPUT_VARIABLE sdk OUTPUT_STRIP_TRAILING_WHITESPACE
                            COMMAND_ERROR_IS_FATAL ANY)
        endif()
        set(CURL_INCLUDE_DIR "${sdk}/usr/include")
        set(CURL_LIBRARY "${sdk}/usr/lib/libcurl.tbd")
    else()
        # Respect the toolchain's sysroot and multiarch directories.
        # 按工具链指定的系统根目录和多架构目录查找。
        list(PREPEND CMAKE_PREFIX_PATH /usr)
        set(CMAKE_FIND_LIBRARY_SUFFIXES ".so")
        find_library(MINT_SHARED_CURL NAMES curl)
        find_path(MINT_CURL_HEADERS curl/curl.h)
        set(CURL_LIBRARY "${MINT_SHARED_CURL}")
        set(CURL_INCLUDE_DIR "${MINT_CURL_HEADERS}")
    endif()

    if(NOT EXISTS "${CURL_LIBRARY}" OR NOT EXISTS "${CURL_INCLUDE_DIR}/curl/curl.h")
        message(FATAL_ERROR "Install the system libcurl development package or configure "
                            "with -DVCPKG_MANIFEST_FEATURES=bundled-curl to use vcpkg.")
    endif()
    # Old vcpkg CMake caches can still point both configurations at static archives.
    # 旧的 CMake 缓存可能仍让 Debug 和 Release 指向 vcpkg 的静态库。
    set(CURL_LIBRARY_DEBUG "${CURL_LIBRARY}")
    set(CURL_LIBRARY_RELEASE "${CURL_LIBRARY}")
    find_package(CURL 7.63 MODULE REQUIRED)
    set(mint_system_curl ON PARENT_SCOPE)
endfunction()
