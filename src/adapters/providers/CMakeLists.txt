mint_add_library(mint_providers
    diagnostics.cpp
    output_schema.cpp
    provider_config.cpp
    anthropic/anthropic.cpp
    anthropic/anthropic_codec.cpp
    anthropic/anthropic_stream.cpp
    catalog/model_capabilities.cpp
    catalog/model_discovery.cpp
    catalog/model_pricing.cpp
    catalog/model_registry.cpp
    catalog/reasoning_profile.cpp
    catalog/models_dev.cpp
    catalog/models_dev_cache.cpp
    catalog/models_dev_pricing.cpp
    common/api_auth.cpp
    common/context.cpp
    common/http_provider.cpp
    common/tool_json.cpp
    common/usage.cpp
    common/wire_codec.cpp
    config/budget_config.cpp
    config/keychain_config.cpp
    config/routes.cpp
    google/gemini.cpp
    google/gemini_codec.cpp
    google/gemini_usage.cpp
    openai/openai.cpp
    openai/responses_codec.cpp
    openai_chat/chat_codec.cpp
    openai_chat/chat_completions.cpp
    openai_chat/chat_stream.cpp
)
target_include_directories(mint_providers PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(mint_providers
    PUBLIC mint_inference mint_settings
    PRIVATE mint_platform mint_transport nlohmann_json::nlohmann_json
)
