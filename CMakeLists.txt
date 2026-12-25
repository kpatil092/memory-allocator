cmake_minimum_required(VERSION 3.16)
project(memory_allocator VERSION 2.0.0 LANGUAGES CXX)

option(MEMORY_ALLOCATOR_BUILD_TESTS "Build Memory Allocator tests" ON)
option(MEMORY_ALLOCATOR_BUILD_BENCHMARKS "Build Memory Allocator benchmarks" ON)

add_library(memory_allocator src/allocator.cpp)
target_include_directories(memory_allocator PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(memory_allocator PUBLIC cxx_std_20)
target_compile_options(memory_allocator PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
target_link_libraries(memory_allocator PUBLIC pthread)

if(MEMORY_ALLOCATOR_BUILD_TESTS)
    enable_testing()
    add_executable(memory_allocator_tests tests/allocator_tests.cpp)
    target_link_libraries(memory_allocator_tests PRIVATE memory_allocator pthread)
    target_compile_options(memory_allocator_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME memory_allocator_tests COMMAND memory_allocator_tests)
endif()

if(MEMORY_ALLOCATOR_BUILD_BENCHMARKS)
    add_executable(memory_allocator_bench benchmarks/allocator_bench.cpp)
    target_link_libraries(memory_allocator_bench PRIVATE memory_allocator pthread)
    target_compile_options(memory_allocator_bench PRIVATE -O3 -Wall -Wextra -Wpedantic)
endif()

install(TARGETS memory_allocator ARCHIVE DESTINATION lib LIBRARY DESTINATION lib)
install(DIRECTORY include/ DESTINATION include)
