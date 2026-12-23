mint_add_library(mint_logging log.cpp options.cpp)
target_link_libraries(mint_logging PRIVATE mint_platform spdlog::spdlog)
