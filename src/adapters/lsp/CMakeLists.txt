mint_add_library(mint_lsp lsp_client.cpp channel.cpp document.cpp format.cpp)
target_link_libraries(mint_lsp PUBLIC mint_tools PRIVATE mint_stdio nlohmann_json::nlohmann_json)
