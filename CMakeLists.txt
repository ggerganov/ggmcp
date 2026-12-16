cmake_minimum_required(VERSION 3.16)
project(ggmcp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(ggmcp
  src/main.cpp
)

target_include_directories(ggmcp PRIVATE vendor)

find_package(Threads REQUIRED)
target_link_libraries(ggmcp PRIVATE Threads::Threads)

if(UNIX AND NOT APPLE)
  target_link_libraries(ggmcp PRIVATE rt)
endif()

enable_testing()
add_test(NAME e2e COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_tests.sh
         $<TARGET_FILE:ggmcp> ${CMAKE_CURRENT_SOURCE_DIR}/tests)
