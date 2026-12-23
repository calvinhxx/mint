cmake_minimum_required(VERSION 3.20)

# Exercise selection before project() without installing packages or probing a compiler.
# 在 project() 之前验证组件选择，无需安装依赖或探测编译器。
set(mint_standalone ON)
set(MINT_AUTO_VCPKG OFF)
set(modules "${CMAKE_CURRENT_LIST_DIR}/../../cmake")

function(check_selection cli expected_adapters expected_features)
    set(MINT_BUILD_CLI ${cli})
    foreach(adapter IN LISTS ARGN)
        set(MINT_BUILD_${adapter} ON)
    endforeach()
    include("${modules}/MintOptions.cmake")
    include("${modules}/MintVcpkg.cmake")
    if(NOT "${mint_adapters}" STREQUAL "${expected_adapters}" OR
       NOT "${VCPKG_MANIFEST_FEATURES}" STREQUAL "${expected_features}")
        message(FATAL_ERROR "Expected [${expected_adapters}] with [${expected_features}], "
                            "got [${mint_adapters}] with [${VCPKG_MANIFEST_FEATURES}]")
    endif()
    if(VCPKG_MANIFEST_DIR)
        if(VCPKG_MANIFEST_NO_DEFAULT_FEATURES OR mint_bundled_curl)
            message(FATAL_ERROR "Mint changed a foreign manifest's defaults or curl selection")
        endif()
    elseif(NOT VCPKG_MANIFEST_NO_DEFAULT_FEATURES OR
           ("bundled-curl" IN_LIST VCPKG_MANIFEST_FEATURES AND NOT mint_bundled_curl))
        message(FATAL_ERROR "Mint ignored the selected manifest features")
    endif()
endfunction()

check_selection(OFF "" "")
check_selection(OFF "session" "json" SESSION)
check_selection(OFF "mcp;lsp" "json;http" MCP LSP)
check_selection(OFF "providers" "json;http" PROVIDERS)
check_selection(ON "providers;session;mcp;lsp" "json;http;logging")

# Preserve explicit additions once, and leave a parent manifest untouched.
# 显式添加的特性只保留一次，宿主项目的清单保持不变。
set(VCPKG_MANIFEST_FEATURES "bundled-curl;json")
check_selection(OFF "providers" "bundled-curl;json;http" PROVIDERS)
set(VCPKG_MANIFEST_DIR "${CMAKE_CURRENT_LIST_DIR}/host")
check_selection(OFF "session" "bundled-curl;json" SESSION)
