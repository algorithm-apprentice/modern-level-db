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

set(MODERN_LEVELDB_AVX2_SOURCES "")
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
      set(
        MODERN_LEVELDB_AVX2_SOURCES
        src/table/full_filter_avx2.cc
        src/table/ribbon_filter_avx2.cc
      )
      set_property(
        SOURCE ${MODERN_LEVELDB_AVX2_SOURCES} APPEND PROPERTY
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
    src/base/prefix_extractor.cc
    src/base/result_internal.cc
    src/cache/sharded_lru_cache_core.cc
    src/diagnostics/dump_command.cc
    src/diagnostics/dump_file.cc
    src/diagnostics/summary_database.cc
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
    src/engine/maintenance.cc
    src/engine/rate_limiter.cc
    src/engine/read_worker_pool.cc
    src/engine/recovery.cc
    src/engine/seek_statistics.cc
    src/engine/snapshot_registry.cc
    src/engine/super_version.cc
    src/engine/table_cache.cc
    src/engine/write_buffer_state.cc
    src/engine/write_path.cc
    src/format/internal_key.cc
    src/format/range_tombstone.cc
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
    src/table/ribbon_filter.cc
    src/table/table.cc
    src/table/table_builder.cc
    src/wal/wal_io.cc
    ${MODERN_LEVELDB_AVX2_SOURCES}
)

include(GNUInstallDirs)

function(modern_leveldb_add_library target)
  add_library("${target}" STATIC ${MODERN_LEVELDB_LIBRARY_SOURCES})
  if(MODERN_LEVELDB_AVX2_SOURCES)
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
      "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>"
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
  include(CMakePackageConfigHelpers)

  set(_modern_leveldb_private_fetched_targets)
  set(MODERN_LEVELDB_CONFIG_FIND_DEPENDENCIES "")
  set(_modern_leveldb_dep_specs
    "SNAPPY|${MODERN_LEVELDB_SNAPPY_TARGET}|${MODERN_LEVELDB_SNAPPY_SOURCE_DIR}|Snappy"
    "ZSTD|${MODERN_LEVELDB_ZSTD_TARGET}|${MODERN_LEVELDB_ZSTD_SOURCE_DIR}|zstd"
    "CRC32C|${MODERN_LEVELDB_CRC32C_TARGET}|${MODERN_LEVELDB_CRC32C_SOURCE_DIR}|Crc32c"
  )
  foreach(_modern_leveldb_spec IN LISTS _modern_leveldb_dep_specs)
    string(REPLACE "|" ";" _modern_leveldb_parts "${_modern_leveldb_spec}")
    list(GET _modern_leveldb_parts 1 _modern_leveldb_dep)
    list(GET _modern_leveldb_parts 2 _modern_leveldb_dep_src)
    list(GET _modern_leveldb_parts 3 _modern_leveldb_pkg)
    if(_modern_leveldb_dep_src)
      # Private fetched static dependencies are linked only for archive symbols,
      # not for public headers; keep raw build-tree include paths build-only and
      # install into a private subdirectory to avoid colliding with system libraries.
      get_target_property(
        _modern_leveldb_dep_includes "${_modern_leveldb_dep}" INTERFACE_INCLUDE_DIRECTORIES
      )
      if(_modern_leveldb_dep_includes)
        set(_modern_leveldb_wrapped_includes)
        foreach(_modern_leveldb_inc IN LISTS _modern_leveldb_dep_includes)
          if(_modern_leveldb_inc MATCHES "^\\$<")
            list(APPEND _modern_leveldb_wrapped_includes "${_modern_leveldb_inc}")
          else()
            list(
              APPEND _modern_leveldb_wrapped_includes "$<BUILD_INTERFACE:${_modern_leveldb_inc}>"
            )
          endif()
        endforeach()
        set_target_properties(
          "${_modern_leveldb_dep}"
          PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${_modern_leveldb_wrapped_includes}"
        )
      endif()
      list(APPEND _modern_leveldb_private_fetched_targets "${_modern_leveldb_dep}")
    else()
      get_target_property(_modern_leveldb_dep_imported "${_modern_leveldb_dep}" IMPORTED)
      if(_modern_leveldb_dep_imported)
        string(
          APPEND MODERN_LEVELDB_CONFIG_FIND_DEPENDENCIES
          "find_dependency(${_modern_leveldb_pkg})\n"
        )
      else()
        message(
          FATAL_ERROR
          "MODERN_LEVELDB_INSTALL=ON requires fetched or IMPORTED ${_modern_leveldb_pkg} targets; "
          "cannot export parent-defined target '${_modern_leveldb_dep}'"
        )
      endif()
    endif()
  endforeach()

  install(
    TARGETS modern_leveldb
    EXPORT modern_leveldbTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  )
  if(_modern_leveldb_private_fetched_targets)
    install(
      TARGETS ${_modern_leveldb_private_fetched_targets}
      EXPORT modern_leveldbTargets
      ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}/modern_leveldb"
      LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/modern_leveldb"
      RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )
  endif()
  install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/" DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
  install(
    EXPORT modern_leveldbTargets
    FILE modern_leveldbTargets.cmake
    NAMESPACE modern_leveldb::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/modern_leveldb"
  )
  configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/modern_leveldbConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/modern_leveldbConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/modern_leveldb"
  )
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/modern_leveldbConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
  )
  install(
    FILES
      "${CMAKE_CURRENT_BINARY_DIR}/modern_leveldbConfig.cmake"
      "${CMAKE_CURRENT_BINARY_DIR}/modern_leveldbConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/modern_leveldb"
  )
  unset(_modern_leveldb_private_fetched_targets)
  unset(_modern_leveldb_dep_specs)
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
