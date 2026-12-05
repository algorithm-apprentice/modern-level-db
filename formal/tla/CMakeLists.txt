cmake_minimum_required(VERSION 3.25)

project(modern_leveldb_tla_trace LANGUAGES CXX)

set(MODERN_LEVELDB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(MODERN_LEVELDB_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(MODERN_LEVELDB_BUILD_EXTENDED_TESTS OFF CACHE BOOL "" FORCE)
set(MODERN_LEVELDB_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(MODERN_LEVELDB_BUILD_STRESS OFF CACHE BOOL "" FORCE)
set(MODERN_LEVELDB_BUILD_PERFORMANCE_TESTS OFF CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../.." modern_leveldb_root EXCLUDE_FROM_ALL)

add_executable(
  modern_leveldb_tla_trace_emitter
  trace_emitter.cc
  "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/support/memory_file_system.cc"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/support/crash_file_system.cc"
)
target_compile_features(modern_leveldb_tla_trace_emitter PRIVATE cxx_std_23)
target_include_directories(
  modern_leveldb_tla_trace_emitter
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../tests"
)
target_link_libraries(
  modern_leveldb_tla_trace_emitter
  PRIVATE
    modern_leveldb::modern_leveldb
)
