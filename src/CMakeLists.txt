# The engine has no dependency on concrete storage, protocols or a terminal.
# 引擎不依赖具体存储、协议实现或终端。
add_subdirectory(engine/core)
add_subdirectory(engine/checkpoints)
add_subdirectory(engine/session_api)
add_subdirectory(engine/tools)
add_subdirectory(engine/agent)
add_subdirectory(engine/inference)
add_subdirectory(engine/runtime)

add_subdirectory(infra/platform)
add_subdirectory(infra/transport)
add_subdirectory(adapters/workspace)
add_subdirectory(adapters/workspace_tools)

foreach(adapter IN LISTS mint_adapters)
    add_subdirectory(adapters/${adapter})
endforeach()

if(TARGET mint_providers)
    add_subdirectory(adapters/settings)
endif()
