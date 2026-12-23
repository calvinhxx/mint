set(mint_adapters "")
foreach(adapter IN ITEMS session)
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
set(mint_bundled_curl OFF)
