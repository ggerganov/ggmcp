cmake_minimum_required(VERSION 3.16)

project(ggmcp VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_executable(ggmcp
  src/main.cpp
  src/config.cpp
  src/server.cpp
  src/tools.cpp
  src/shell.cpp
  src/fsutil.cpp
)

target_include_directories(ggmcp PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/vendor
)

target_link_libraries(ggmcp PRIVATE Threads::Threads)

if(WIN32)
  target_link_libraries(ggmcp PRIVATE ws2_32)
endif()

if(MSVC)
  target_compile_options(ggmcp PRIVATE /utf-8)
endif()

enable_testing()

add_executable(ggmcp_e2e tests/e2e.cpp)
target_include_directories(ggmcp_e2e PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/vendor
)
target_link_libraries(ggmcp_e2e PRIVATE Threads::Threads)
if(WIN32)
  target_link_libraries(ggmcp_e2e PRIVATE ws2_32)
endif()
if(MSVC)
  target_compile_options(ggmcp_e2e PRIVATE /utf-8)
endif()

add_test(NAME e2e COMMAND ggmcp_e2e $<TARGET_FILE:ggmcp>)
