mint_add_library(mint_core
    plan.cpp
    session.cpp
    summary.cpp
    text.cpp
    worker_group.cpp
)
target_link_libraries(mint_core PUBLIC Threads::Threads)
