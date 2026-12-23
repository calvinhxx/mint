mint_add_library(mint_inference
    budget.cpp
    context_policy.cpp
    model_catalog.cpp
    model_router.cpp
)
target_link_libraries(mint_inference PUBLIC mint_core)
