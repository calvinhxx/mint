mint_add_library(mint_mcp mcp_client.cpp channel.cpp tool_schema.cpp http_result.cpp search_results.cpp web_search.cpp)
target_link_libraries(mint_mcp PUBLIC mint_tools PRIVATE mint_stdio mint_transport nlohmann_json::nlohmann_json)
