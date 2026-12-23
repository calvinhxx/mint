add_library(mint_session_api INTERFACE)
target_include_directories(mint_session_api INTERFACE "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_compile_features(mint_session_api INTERFACE cxx_std_20)
target_link_libraries(mint_session_api INTERFACE mint_core mint_checkpoints)
