# The executable needs every adapter. A headless host opts in to each one.
# 完整命令行需要所有适配器，无界面宿主按需启用各个适配器。
option(MINT_BUILD_CLI "Build the complete command-line application" ${mint_standalone})
set(mint_adapters "")
foreach(adapter IN ITEMS providers session mcp lsp)
    string(TOUPPER "${adapter}" component)
    if(NOT MINT_BUILD_CLI)
        option(MINT_BUILD_${component} "Include the ${adapter} adapter in a headless build" OFF)
    endif()
    if(MINT_BUILD_CLI OR MINT_BUILD_${component})
        list(APPEND mint_adapters "${adapter}")
    endif()
endforeach()

# Package discovery and the vcpkg manifest use the same requirements.
# CMake 查找包和 vcpkg 清单共用同一组依赖需求。
set(mint_dependencies "")
if(mint_adapters)
    list(APPEND mint_dependencies json)
endif()
if("providers" IN_LIST mint_adapters OR "mcp" IN_LIST mint_adapters)
    list(APPEND mint_dependencies http)
endif()
if(MINT_BUILD_CLI)
    list(APPEND mint_dependencies logging)
endif()
set(mint_bundled_curl OFF)
