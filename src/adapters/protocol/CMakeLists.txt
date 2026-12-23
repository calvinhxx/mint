mint_add_library(mint_protocol request.cpp events.cpp)
target_link_libraries(mint_protocol PUBLIC mint_runtime PRIVATE nlohmann_json::nlohmann_json)
