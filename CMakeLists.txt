cmake_minimum_required(VERSION 3.16)
project(ggmcp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(ggmcp
    src/main.cpp
    src/json.cpp
    src/util.cpp
    src/tools.cpp
    src/server.cpp
    src/net.cpp
)

set_target_properties(ggmcp PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
foreach(_config DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
    set_target_properties(ggmcp PROPERTIES RUNTIME_OUTPUT_DIRECTORY_${_config} "${CMAKE_BINARY_DIR}")
endforeach()

if(MSVC)
    target_compile_definitions(ggmcp PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(ggmcp PRIVATE /W4)
else()
    target_compile_options(ggmcp PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WIN32)
    target_link_libraries(ggmcp PRIVATE ws2_32)
endif()

enable_testing()

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ggmcp.py")
    add_test(
        NAME ggmcp_tests
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ggmcp.py"
                --binary "$<TARGET_FILE:ggmcp>"
    )
endif()
