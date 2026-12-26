mint_add_library(mint_settings
    config_io.cpp
    env_config.cpp
    runtime_config.cpp
    settings.cpp
    user_config.cpp
)
target_link_libraries(mint_settings PRIVATE mint_core mint_platform nlohmann_json::nlohmann_json)
