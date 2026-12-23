add_test(NAME build_options COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/quality/build_options.cmake")
set_tests_properties(build_options PROPERTIES LABELS "quality;build" TIMEOUT 10)

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME compatibility_boundaries
        COMMAND "${Python3_EXECUTABLE}" -E -B "${PROJECT_SOURCE_DIR}/tools/quality/check_compatibility_boundaries.py"
                --project-root "${PROJECT_SOURCE_DIR}")
    add_test(NAME quality_rules
        COMMAND "${Python3_EXECUTABLE}" -E -B -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/quality")
    set_tests_properties(compatibility_boundaries quality_rules PROPERTIES
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" LABELS "quality" TIMEOUT 30)
else()
    message(STATUS "Python 3 unavailable, skipping source checks and loopback integration tests")
endif()

add_subdirectory(unit)
include(embedding/register.cmake)
if(TARGET mint)
    add_subdirectory(integration)
endif()
