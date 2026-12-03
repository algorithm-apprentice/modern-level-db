cmake_minimum_required(VERSION 3.25)

project(
  modern_leveldb
  VERSION 0.1.0
  DESCRIPTION "A ground-up C++23 reimplementation of LevelDB"
  LANGUAGES CXX
)

option(
  MODERN_LEVELDB_BUILD_TESTS
  "Build Modern LevelDB tests"
  ${PROJECT_IS_TOP_LEVEL}
)
option(
  MODERN_LEVELDB_WARNINGS_AS_ERRORS
  "Treat Modern LevelDB compiler warnings as errors"
  ON
)
option(MODERN_LEVELDB_BUILD_EXTENDED_TESTS "Build model, compatibility, and crash tests" OFF)
option(MODERN_LEVELDB_BUILD_FUZZERS "Build coverage-guided libFuzzer targets" OFF)
option(MODERN_LEVELDB_BUILD_STRESS "Build the local database stress driver" OFF)
option(MODERN_LEVELDB_BUILD_BENCHMARKS "Build the comparative database benchmark" OFF)
option(MODERN_LEVELDB_BUILD_PERFORMANCE_TESTS "Build the selected-workload profiling harness" OFF)
option(MODERN_LEVELDB_INSTALL "Generate install rules for Modern LevelDB" OFF)
include("${CMAKE_CURRENT_LIST_DIR}/cmake/WindowsBackend.cmake")
set(MODERN_LEVELDB_BUILD_TOOLS_DEFAULT OFF)
if(PROJECT_IS_TOP_LEVEL AND
   (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM))
  set(MODERN_LEVELDB_BUILD_TOOLS_DEFAULT ON)
endif()
option(
  MODERN_LEVELDB_BUILD_TOOLS
  "Build Modern LevelDB command-line tools"
  ${MODERN_LEVELDB_BUILD_TOOLS_DEFAULT}
)
unset(MODERN_LEVELDB_BUILD_TOOLS_DEFAULT)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/CompilerWarnings.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/CompressionDependencies.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/Crc32cDependency.cmake")
find_package(Threads REQUIRED)
modern_leveldb_compression_dependencies(
  MODERN_LEVELDB_SNAPPY_TARGET
  MODERN_LEVELDB_ZSTD_TARGET
)
modern_leveldb_crc32c_dependency(MODERN_LEVELDB_CRC32C_TARGET)

set(MODERN_LEVELDB_AVX2_SOURCE "")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|i.86)$" AND
   (NOT CMAKE_OSX_ARCHITECTURES OR CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64"))
  if(MSVC)
    set(MODERN_LEVELDB_AVX2_FLAG "/arch:AVX2")
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(MODERN_LEVELDB_AVX2_FLAG "-mavx2")
  endif()
  if(DEFINED MODERN_LEVELDB_AVX2_FLAG)
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("${MODERN_LEVELDB_AVX2_FLAG}" MODERN_LEVELDB_HAVE_AVX2_PROBE)
    if(MODERN_LEVELDB_HAVE_AVX2_PROBE)
      set(MODERN_LEVELDB_AVX2_SOURCE src/table/full_filter_avx2.cc)
      set_property(
        SOURCE "${MODERN_LEVELDB_AVX2_SOURCE}" APPEND PROPERTY
        COMPILE_OPTIONS "${MODERN_LEVELDB_AVX2_FLAG}"
      )
    endif()
  endif()
endif()

set(
  MODERN_LEVELDB_LIBRARY_SOURCES
    src/api/block_cache.cc
    src/api/database.cc
    src/api/iterator.cc
    src/api/multi_get.cc
    src/api/snapshot.cc
    src/api/write_batch.cc
    src/base/coding.cc
    src/base/comparator.cc
    src/base/crc32c.cc
    src/base/error.cc
    src/base/hash.cc
    src/base/result_internal.cc
    src/cache/sharded_lru_cache_core.cc
    src/diagnostics/dump_command.cc
    src/diagnostics/dump_file.cc
    src/engine/build_table.cc
    src/engine/compaction.cc
    src/engine/compaction_picker.cc
    src/engine/database.cc
    src/engine/database_background.cc
    src/engine/database_read.cc
    src/engine/database_write.cc
    src/engine/db_iterator.cc
    src/engine/flush.cc
    src/engine/iterators.cc
    src/engine/lookup.cc
    src/engine/recovery.cc
    src/engine/seek_statistics.cc
    src/engine/snapshot_registry.cc
    src/engine/super_version.cc
    src/engine/table_cache.cc
    src/engine/write_buffer_state.cc
    src/engine/write_path.cc
    src/format/internal_key.cc
    src/format/wal_format.cc
    src/format/write_batch.cc
    src/memory/arena.cc
    src/memory/memtable.cc
    src/metadata/filenames.cc
    src/metadata/version.cc
    src/metadata/version_edit.cc
    src/metadata/version_set.cc
    src/platform/clock.cc
    src/platform/file_system.cc
    src/platform/path.cc
    src/platform/serial_executor.cc
    src/table/block.cc
    src/table/block_builder.cc
    src/table/block_format.cc
    src/table/bloom_filter.cc
    src/table/clock_block_cache.cc
    src/table/compression.cc
    src/table/filter_block.cc
    src/table/full_filter.cc
    src/table/full_filter_dispatch.cc
    src/table/full_filter_scalar.cc
    src/table/table.cc
    src/table/table_builder.cc
    src/wal/wal_io.cc
    ${MODERN_LEVELDB_AVX2_SOURCE}
)

function(modern_leveldb_add_library target)
  add_library("${target}" STATIC ${MODERN_LEVELDB_LIBRARY_SOURCES})
  if(MODERN_LEVELDB_AVX2_SOURCE)
    target_compile_definitions("${target}" PRIVATE MODERN_LEVELDB_HAVE_AVX2_PROBE)
  endif()
  if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(
      "${target}"
      PRIVATE
        src/platform/posix_file_system.cc
        src/diagnostics/posix_output.cc
    )
    target_compile_definitions("${target}" PRIVATE MODERN_LEVELDB_HAVE_POSIX_FILE_SYSTEM)
  elseif(MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
    target_sources(
      "${target}" PRIVATE src/platform/windows_file_system.cc src/diagnostics/windows_output.cc
    )
    target_compile_definitions("${target}" PRIVATE MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  endif()
  target_compile_features("${target}" PUBLIC cxx_std_23)
  target_include_directories(
    "${target}"
    PUBLIC
      "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>"
      "$<INSTALL_INTERFACE:include>"
    PRIVATE
      "${PROJECT_SOURCE_DIR}/src"
  )
  target_link_libraries(
    "${target}"
    PUBLIC Threads::Threads
    PRIVATE
      "${MODERN_LEVELDB_SNAPPY_TARGET}"
      "${MODERN_LEVELDB_ZSTD_TARGET}"
      "${MODERN_LEVELDB_CRC32C_TARGET}"
  )
  modern_leveldb_set_project_warnings("${target}" PRIVATE)
endfunction()

modern_leveldb_add_library(modern_leveldb)
add_library(modern_leveldb::modern_leveldb ALIAS modern_leveldb)

if(MODERN_LEVELDB_INSTALL)
  include(GNUInstallDirs)
  install(
    TARGETS modern_leveldb
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  )
  install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
endif()

if(MODERN_LEVELDB_BUILD_TESTS)
  include(CTest)
endif()

if(MODERN_LEVELDB_BUILD_EXTENDED_TESTS)
  if(NOT MODERN_LEVELDB_BUILD_TESTS OR NOT BUILD_TESTING)
    message(FATAL_ERROR "Extended tests require MODERN_LEVELDB_BUILD_TESTS and BUILD_TESTING")
  endif()
  if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
     NOT MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
    message(FATAL_ERROR "Extended database tests require an admitted native backend")
  endif()
endif()

if(MODERN_LEVELDB_BUILD_BENCHMARKS)
  if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
     NOT MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
    message(FATAL_ERROR "Ordinary database benchmarks require an admitted native backend")
  endif()
endif()

if(MODERN_LEVELDB_BUILD_PERFORMANCE_TESTS)
  if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
     NOT MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
    message(FATAL_ERROR "Selected-workload profiling requires an admitted native backend")
  endif()
endif()

if(MODERN_LEVELDB_BUILD_STRESS)
  if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
     NOT MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
    message(FATAL_ERROR "The local database stress driver requires an admitted native backend")
  endif()
endif()

if(MODERN_LEVELDB_BUILD_EXTENDED_TESTS OR MODERN_LEVELDB_BUILD_BENCHMARKS OR
   MODERN_LEVELDB_BUILD_PERFORMANCE_TESTS)
  if(MODERN_LEVELDB_BUILD_PERFORMANCE_TESTS)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/GoogleBenchmark.cmake")
    modern_leveldb_add_google_benchmark()
  endif()
  include("${CMAKE_CURRENT_LIST_DIR}/cmake/LevelDbReference.cmake")
  modern_leveldb_add_reference()
  if(MODERN_LEVELDB_BUILD_PERFORMANCE_TESTS AND MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
    target_compile_options(modern_leveldb PRIVATE /Zi /Zo)
    target_compile_options(leveldb PRIVATE /Zi /Zo)
  endif()
endif()

if(MODERN_LEVELDB_BUILD_TESTS AND BUILD_TESTING)
  add_subdirectory(tests)
endif()

if(MODERN_LEVELDB_BUILD_TOOLS)
  if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
     NOT MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
    message(FATAL_ERROR "Modern LevelDB command-line tools require an admitted native backend")
  endif()
  add_subdirectory(tools)
endif()

if(MODERN_LEVELDB_BUILD_FUZZERS)
  enable_testing()
  add_subdirectory(fuzz)
endif()

if(MODERN_LEVELDB_BUILD_STRESS)
  add_subdirectory(stress)
endif()

if(MODERN_LEVELDB_BUILD_BENCHMARKS OR MODERN_LEVELDB_BUILD_PERFORMANCE_TESTS)
  enable_testing()
  add_subdirectory(benchmarks)
endif()
