mint_add_library(mint_session
    checkpoint_codec.cpp
    journal_index.cpp
    model_preferences.cpp
    prompt_history.cpp
    session_file.cpp
    session_store.cpp
    snapshot_codec.cpp
    turn_journal.cpp
)
target_link_libraries(mint_session PUBLIC mint_session_api PRIVATE mint_platform nlohmann_json::nlohmann_json)
