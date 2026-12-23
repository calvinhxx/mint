mint_add_library(mint_checkpoints
    checkpoint_archive.cpp
    checkpoint_hunks.cpp
    undo_progress.cpp
)
target_link_libraries(mint_checkpoints PRIVATE mint_core)
