# Standalone CLI only. Keep relative paths so --prefix and CPack both relocate the tree.
# 仅用于独立命令行构建。使用相对路径，支持 --prefix 和 CPack 重定位整个目录。
include(GNUInstallDirs)
install(TARGETS mint RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT CLI)
install(FILES README.md DESTINATION "${CMAKE_INSTALL_DOCDIR}" COMPONENT CLI)
install(DIRECTORY docs DESTINATION "${CMAKE_INSTALL_DOCDIR}" COMPONENT CLI FILES_MATCHING PATTERN "*.md")
set(mint_license_dir "${CMAKE_INSTALL_DATADIR}/licenses/mint")
install(FILES LICENSE DESTINATION "${mint_license_dir}" COMPONENT CLI)

# Manifest builds have an isolated package tree. Include the notices for transitive dependencies.
# 清单构建具有独立的依赖目录，同时打包间接依赖的许可声明。
if(VCPKG_MANIFEST_MODE AND VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
    set(mint_share "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share")
elseif(spdlog_DIR AND EXISTS "${spdlog_DIR}/../vcpkg-cmake/copyright")
    # A preinstalled vcpkg prefix may be supplied via CMAKE_PREFIX_PATH.
    # 预装的 vcpkg 依赖也可以通过 CMAKE_PREFIX_PATH 指定。
    get_filename_component(mint_share "${spdlog_DIR}" DIRECTORY)
endif()
if(mint_share AND EXISTS "${mint_share}")
    file(GLOB mint_notices LIST_DIRECTORIES false "${mint_share}/*/copyright")
    foreach(notice IN LISTS mint_notices)
        get_filename_component(package_dir "${notice}" DIRECTORY)
        get_filename_component(package_name "${package_dir}" NAME)
        install(FILES "${notice}" DESTINATION "${mint_license_dir}/${package_name}" COMPONENT CLI)
    endforeach()
endif()

# Resolve only linked DLLs alongside the Windows executable. Ignore OS-provided dependencies.
# 只收集 Windows 可执行文件旁实际链接的 DLL，排除操作系统提供的依赖。
if(WIN32)
    set(mint_dlls [=[
        file(GET_RUNTIME_DEPENDENCIES
            EXECUTABLES "$<TARGET_FILE:mint>"
            RESOLVED_DEPENDENCIES_VAR dependencies
            PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
            POST_EXCLUDE_REGEXES "[/\\\\][Ww][Ii][Nn][Dd][Oo][Ww][Ss][/\\\\]")
        foreach(dll IN LISTS dependencies)
            get_filename_component(dir "${dll}" DIRECTORY)
            if(dir STREQUAL "$<TARGET_FILE_DIR:mint>")
                file(INSTALL DESTINATION "${CMAKE_INSTALL_PREFIX}/@CMAKE_INSTALL_BINDIR@" TYPE FILE FILES "${dll}")
            endif()
        endforeach()
    ]=])
    string(CONFIGURE "${mint_dlls}" mint_dlls @ONLY)
    install(CODE "${mint_dlls}" COMPONENT CLI)
endif()

# Prefer the target architecture, including cross builds, over the build machine.
# 优先采用目标架构，交叉编译时不能使用构建机器的架构。
string(TOLOWER "${CMAKE_SYSTEM_NAME}" mint_os)
set(mint_arch "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE)
    set(mint_os macos)
    if(CMAKE_OSX_ARCHITECTURES)
        list(LENGTH CMAKE_OSX_ARCHITECTURES mint_slices)
        if(mint_slices GREATER 1)
            set(mint_arch universal)
        else()
            set(mint_arch "${CMAKE_OSX_ARCHITECTURES}")
        endif()
    endif()
elseif(WIN32 AND CMAKE_VS_PLATFORM_NAME)
    set(mint_arch "${CMAKE_VS_PLATFORM_NAME}")
endif()
string(TOLOWER "${mint_arch}" mint_arch)
if(mint_arch MATCHES "^(amd64|x64)$")
    set(mint_arch x86_64)
elseif(mint_arch STREQUAL "aarch64")
    set(mint_arch arm64)
elseif(mint_arch STREQUAL "win32")
    set(mint_arch x86)
endif()

# ZIP avoids AppleDouble metadata files in macOS archives and preserves executable permissions.
# ZIP 在 macOS 上可避免生成 AppleDouble 元数据文件，并保留可执行权限。
if(WIN32 OR APPLE)
    set(CPACK_GENERATOR ZIP)
else()
    set(CPACK_GENERATOR TGZ)
endif()
set(CPACK_PACKAGE_NAME mint)
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_FILE_NAME "mint-${PROJECT_VERSION}-${mint_os}-${mint_arch}")
set(CPACK_PACKAGE_DIRECTORY "${PROJECT_BINARY_DIR}/packages")
set(CPACK_PACKAGE_CHECKSUM SHA256)
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
set(CPACK_INSTALL_CMAKE_PROJECTS "${PROJECT_BINARY_DIR};${PROJECT_NAME};CLI;/")
include(CPack)
