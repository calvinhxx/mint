add_executable(backend_host "${CMAKE_CURRENT_LIST_DIR}/backend.cpp")
mint_target_defaults(backend_host)
target_link_libraries(backend_host PRIVATE mint_runtime)
add_test(NAME embedded_backend COMMAND backend_host)
set_tests_properties(embedded_backend PROPERTIES LABELS "integration;embedding;runtime" TIMEOUT 15)

if(NOT CMAKE_CROSSCOMPILING)
    # Verify hosts built for the same target and configuration as the parent.
    # 验证宿主使用与父工程相同的目标架构和构建配置。
    set(host_generator_args)
    if(CMAKE_GENERATOR_PLATFORM)
        list(APPEND host_generator_args --build-generator-platform "${CMAKE_GENERATOR_PLATFORM}")
    endif()
    if(CMAKE_CONFIGURATION_TYPES)
        list(APPEND host_generator_args --build-config "$<CONFIG>")
    endif()
    set(host_build_options "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}")
    if(NOT CMAKE_CONFIGURATION_TYPES)
        list(APPEND host_build_options "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}")
    endif()
    if(APPLE)
        string(REPLACE ";" "\\;" host_architectures "${CMAKE_OSX_ARCHITECTURES}")
        list(APPEND host_build_options "-DCMAKE_OSX_ARCHITECTURES=${host_architectures}")
    endif()
    foreach(module IN ITEMS core runtime)
        add_test(NAME embedded_${module} COMMAND "${CMAKE_CTEST_COMMAND}"
            --build-and-test "${CMAKE_CURRENT_LIST_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/host-${module}"
            --build-generator "${CMAKE_GENERATOR}"
            ${host_generator_args}
            --build-noclean
            --build-target ${module}_host
            --build-options ${host_build_options}
            --test-command ${module}_host
        )
        set_tests_properties(embedded_${module} PROPERTIES LABELS "integration;embedding;${module}" TIMEOUT 180)
    endforeach()
endif()
