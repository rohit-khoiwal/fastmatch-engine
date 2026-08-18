cmake_minimum_required(VERSION 3.20)
project(fastmatch_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_compile_options(-Wall -Wextra)

find_package(Threads REQUIRED)

add_library(fastmatch_core
  src/OrderBook.cpp
  src/MatchingEngine.cpp
)
target_include_directories(fastmatch_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(fastmatch_core PUBLIC Threads::Threads)

add_executable(fastmatch src/main.cpp)
target_link_libraries(fastmatch PRIVATE fastmatch_core)

add_executable(fastmatch_bench src/benchmark.cpp)
target_link_libraries(fastmatch_bench PRIVATE fastmatch_core)

enable_testing()
add_executable(fastmatch_tests tests/test_engine.cpp)
target_link_libraries(fastmatch_tests PRIVATE fastmatch_core)
add_test(NAME unit COMMAND fastmatch_tests)
