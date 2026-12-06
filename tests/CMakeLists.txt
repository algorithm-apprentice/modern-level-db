include(FetchContent)

if(NOT DEFINED BUILD_GMOCK)
  set(BUILD_GMOCK OFF)
endif()
if(NOT DEFINED INSTALL_GTEST)
  set(INSTALL_GTEST OFF)
endif()
if(NOT DEFINED gtest_force_shared_crt)
  set(gtest_force_shared_crt ON)
endif()

FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.17.0
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(googletest)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_executable(
  modern_leveldb_unit_tests
  unit/api/multi_get_internal_test.cc
  unit/base/bytes_test.cc
  unit/base/coding_test.cc
  unit/base/comparator_test.cc
  unit/base/crc32c_test.cc
  unit/base/hash_test.cc
  unit/base/prefix_extractor_test.cc
  unit/base/result_test.cc
  unit/cache/sharded_lru_cache_test.cc
  unit/diagnostics/dump_command_test.cc
  unit/diagnostics/dump_file_test.cc
  unit/diagnostics/summary_database_test.cc
  unit/engine/build_table_test.cc
  unit/engine/compaction_test.cc
  unit/engine/compaction_picker_test.cc
  unit/engine/database_background_test.cc
  unit/engine/database_lifecycle_test.cc
  unit/engine/database_read_test.cc
  unit/engine/database_write_test.cc
  unit/engine/dependency_test.cc
  unit/engine/db_iterator_test.cc
  unit/engine/flush_test.cc
  unit/engine/iterators_test.cc
  unit/engine/lookup_test.cc
  unit/engine/maintenance_test.cc
  unit/engine/modern_architecture_regression_test.cc
  unit/engine/rate_limiter_test.cc
  unit/engine/read_worker_pool_test.cc
  unit/engine/recovery_test.cc
  unit/engine/seek_statistics_test.cc
  unit/engine/snapshot_registry_test.cc
  unit/engine/super_version_test.cc
  unit/engine/table_cache_test.cc
  unit/engine/write_buffer_state_test.cc
  unit/engine/write_path_test.cc
  unit/format/internal_key_test.cc
  unit/format/range_tombstone_test.cc
  unit/format/wal_format_test.cc
  unit/format/write_batch_test.cc
  unit/memory/arena_test.cc
  unit/memory/memtable_test.cc
  unit/memory/skiplist_test.cc
  unit/metadata/filenames_test.cc
  unit/metadata/version_edit_test.cc
  unit/metadata/version_set_test.cc
  unit/metadata/version_test.cc
  unit/platform/clock_test.cc
  unit/platform/crash_observation_test.cc
  unit/platform/reference_directory_test.cc
  unit/platform/file_system_test.cc
  unit/platform/mapped_read_limiter_test.cc
  unit/platform/serial_executor_test.cc
  unit/stress/crash_stress_worker_test.cc
  unit/stress/concurrent_stress_test.cc
  unit/stress/linearizability_test.cc
  unit/stress/mixed_stress_test.cc
  unit/stress/option_fault_stress_test.cc
  unit/stress/stress_test.cc
  unit/support/database_model_test.cc
  unit/table/block_cache_test.cc
  unit/table/block_format_test.cc
  unit/table/block_test.cc
  unit/table/bloom_filter_test.cc
  unit/table/clock_block_cache_test.cc
  unit/table/compression_test.cc
  unit/table/filter_block_test.cc
  unit/table/full_filter_test.cc
  unit/table/partitioned_table_test.cc
  unit/table/ribbon_filter_test.cc
  unit/table/table_builder_test.cc
  unit/table/table_test.cc
  unit/toolchain_test.cc
  unit/wal/wal_io_test.cc
  "${PROJECT_SOURCE_DIR}/stress/crash_stress_worker.cc"
  "${PROJECT_SOURCE_DIR}/stress/concurrent_stress.cc"
  "${PROJECT_SOURCE_DIR}/stress/fault_scenarios.cc"
  "${PROJECT_SOURCE_DIR}/stress/linearizability.cc"
  "${PROJECT_SOURCE_DIR}/stress/liveness_scenario.cc"
  "${PROJECT_SOURCE_DIR}/stress/mixed_stress.cc"
  "${PROJECT_SOURCE_DIR}/stress/mixed_stress_runner.cc"
  "${PROJECT_SOURCE_DIR}/stress/option_fault_campaign.cc"
  "${PROJECT_SOURCE_DIR}/stress/option_fault_stress.cc"
  "${PROJECT_SOURCE_DIR}/stress/stress.cc"
  "${PROJECT_SOURCE_DIR}/stress/stress_support.cc"
  support/memory_file_system.cc
)
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_sources(
    modern_leveldb_unit_tests
    PRIVATE
      unit/diagnostics/posix_output_test.cc
      unit/platform/posix_file_system_test.cc
      unit/table/table_posix_test.cc
  )
endif()
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  target_sources(
    modern_leveldb_unit_tests
    PRIVATE
      unit/engine/database_native_test.cc
      unit/table/table_native_test.cc
      unit/wal/wal_io_native_test.cc
  )
else()
  target_sources(
    modern_leveldb_unit_tests
    PRIVATE
      unit/engine/database_without_posix_test.cc
  )
endif()
if(MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  add_executable(modern_leveldb_windows_lock_child support/windows_lock_child.cc)
  target_include_directories(modern_leveldb_windows_lock_child PRIVATE "${PROJECT_SOURCE_DIR}/src")
  target_link_libraries(modern_leveldb_windows_lock_child PRIVATE modern_leveldb::modern_leveldb)
  modern_leveldb_set_project_warnings(modern_leveldb_windows_lock_child PRIVATE)
  target_sources(
    modern_leveldb_unit_tests
    PRIVATE
      unit/platform/windows_file_system_test.cc
      unit/engine/database_windows_test.cc
      unit/diagnostics/windows_output_test.cc
  )
  target_compile_definitions(
    modern_leveldb_unit_tests
    PRIVATE MODERN_LEVELDB_WINDOWS_LOCK_CHILD="$<TARGET_FILE:modern_leveldb_windows_lock_child>"
  )
  add_dependencies(modern_leveldb_unit_tests modern_leveldb_windows_lock_child)
endif()
target_include_directories(
  modern_leveldb_unit_tests
  PRIVATE "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(
  modern_leveldb_unit_tests
  PRIVATE
    modern_leveldb::modern_leveldb
    GTest::gtest_main
)
modern_leveldb_set_project_warnings(modern_leveldb_unit_tests PRIVATE)

include(GoogleTest)
set(modern_leveldb_gtest_discovery_timeout 5)
if(WIN32)
  # Cold Windows runners can exceed GoogleTest's five-second discovery default.
  set(modern_leveldb_gtest_discovery_timeout 30)
endif()
set(unit_test_timeout 10)
if(MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  # The kernel-lock case owns three child runs, each bounded to five seconds.
  set(unit_test_timeout 30)
endif()
gtest_discover_tests(
  modern_leveldb_unit_tests
  DISCOVERY_TIMEOUT "${modern_leveldb_gtest_discovery_timeout}"
  PROPERTIES
    LABELS unit
    TIMEOUT "${unit_test_timeout}"
)
unset(unit_test_timeout)

add_executable(
  modern_leveldb_cache_allocation_tests
  unit/cache/cache_allocation_test.cc
  support/memory_file_system.cc
)
target_include_directories(
  modern_leveldb_cache_allocation_tests
  PRIVATE "${PROJECT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(
  modern_leveldb_cache_allocation_tests
  PRIVATE modern_leveldb::modern_leveldb GTest::gtest_main
)
modern_leveldb_set_project_warnings(modern_leveldb_cache_allocation_tests PRIVATE)
gtest_discover_tests(
  modern_leveldb_cache_allocation_tests
  DISCOVERY_TIMEOUT "${modern_leveldb_gtest_discovery_timeout}"
  PROPERTIES
    LABELS "unit;alloc_hook"
    TIMEOUT 10
)

add_executable(
  modern_leveldb_write_failure_tests
  unit/engine/write_allocation_failure_test.cc
  unit/engine/write_allocation_protocol_test.cc
  support/memory_file_system.cc
)
target_include_directories(
  modern_leveldb_write_failure_tests
  PRIVATE "${PROJECT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_link_libraries(
  modern_leveldb_write_failure_tests
  PRIVATE modern_leveldb::modern_leveldb GTest::gtest_main
)
modern_leveldb_set_project_warnings(modern_leveldb_write_failure_tests PRIVATE)
gtest_discover_tests(
  modern_leveldb_write_failure_tests
  DISCOVERY_TIMEOUT "${modern_leveldb_gtest_discovery_timeout}"
  PROPERTIES LABELS "unit;alloc_hook" TIMEOUT 10
)

add_executable(
  modern_leveldb_public_api_tests
  unit/api/block_cache_policy_test.cc
  unit/api/dependency_api_test.cc
  unit/api/public_api_test.cc
)
if(MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  target_sources(
    modern_leveldb_public_api_tests PRIVATE
      unit/api/file_system_windows_first_test.cc
      unit/api/file_system_windows_last_test.cc
      unit/api/public_api_windows_test.cc
  )
endif()
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  target_sources(
    modern_leveldb_public_api_tests
    PRIVATE
      unit/api/public_api_native_test.cc
      unit/api/public_multiget_test.cc
  )
else()
  target_sources(
    modern_leveldb_public_api_tests
    PRIVATE
      unit/api/public_api_without_posix_test.cc
  )
endif()
target_link_libraries(
  modern_leveldb_public_api_tests
  PRIVATE
    modern_leveldb::modern_leveldb
    GTest::gtest_main
)
modern_leveldb_set_project_warnings(modern_leveldb_public_api_tests PRIVATE)
set(public_api_test_timeout 10)
if(MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  # Native Windows FlushFileBuffers() tests run concurrently across parallel ctest workers.
  set(public_api_test_timeout 30)
endif()
gtest_discover_tests(
  modern_leveldb_public_api_tests
  DISCOVERY_TIMEOUT "${modern_leveldb_gtest_discovery_timeout}"
  PROPERTIES
    LABELS unit
    TIMEOUT "${public_api_test_timeout}"
)
unset(public_api_test_timeout)

add_executable(
  modern_leveldb_compression_failure_tests
  unit/table/compression_failure_test.cc
  "${PROJECT_SOURCE_DIR}/src/base/error.cc"
  "${PROJECT_SOURCE_DIR}/src/table/compression.cc"
)
target_compile_features(modern_leveldb_compression_failure_tests PRIVATE cxx_std_23)
target_include_directories(
  modern_leveldb_compression_failure_tests
  PRIVATE "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/include"
)
target_include_directories(
  modern_leveldb_compression_failure_tests
  SYSTEM PRIVATE
    "$<TARGET_PROPERTY:${MODERN_LEVELDB_SNAPPY_TARGET},INTERFACE_INCLUDE_DIRECTORIES>"
    "$<TARGET_PROPERTY:${MODERN_LEVELDB_ZSTD_TARGET},INTERFACE_INCLUDE_DIRECTORIES>"
)
target_link_libraries(modern_leveldb_compression_failure_tests PRIVATE GTest::gtest_main)
modern_leveldb_set_project_warnings(modern_leveldb_compression_failure_tests PRIVATE)
gtest_discover_tests(
  modern_leveldb_compression_failure_tests
  DISCOVERY_TIMEOUT "${modern_leveldb_gtest_discovery_timeout}"
  PROPERTIES LABELS "unit;codec_unit" TIMEOUT 10
)

add_executable(
  modern_leveldb_block_checksum_tests
  unit/table/block_checksum_test.cc
  "${PROJECT_SOURCE_DIR}/src/table/block_format.cc"
  "${PROJECT_SOURCE_DIR}/src/base/crc32c.cc"
)
target_include_directories(
  modern_leveldb_block_checksum_tests
  PRIVATE "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
)
target_include_directories(
  modern_leveldb_block_checksum_tests
  SYSTEM PRIVATE
    "$<TARGET_PROPERTY:${MODERN_LEVELDB_CRC32C_TARGET},INTERFACE_INCLUDE_DIRECTORIES>"
)
target_link_libraries(
  modern_leveldb_block_checksum_tests PRIVATE modern_leveldb::modern_leveldb GTest::gtest_main
)
modern_leveldb_set_project_warnings(modern_leveldb_block_checksum_tests PRIVATE)
gtest_discover_tests(
  modern_leveldb_block_checksum_tests
  DISCOVERY_TIMEOUT "${modern_leveldb_gtest_discovery_timeout}"
  PROPERTIES LABELS "unit;codec_unit" TIMEOUT 10
)

add_test(
  NAME stress.crash_runner_contracts
  COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/tools/crash_stress_test.py"
)
set_tests_properties(stress.crash_runner_contracts PROPERTIES LABELS "unit;script" TIMEOUT 30)

add_test(
  NAME stress.campaign_runner_contracts
  COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/tools/local_stress_campaign_test.py"
)
set_tests_properties(stress.campaign_runner_contracts PROPERTIES LABELS "unit;script" TIMEOUT 30)

set(consumer_scenarios
  module_shadow default_tests tests_disabled gtest_options dependency_targets
  crc32c_parent_target dependency_parent_values dependency_shared_only windows_arm64ec_rejected
)
if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  list(APPEND consumer_scenarios tools_without_project_tests)
endif()
foreach(
  scenario
  IN LISTS consumer_scenarios
)
  add_test(
    NAME "cmake.${scenario}"
    COMMAND "${CMAKE_COMMAND}"
      --fresh
      -S "${CMAKE_CURRENT_SOURCE_DIR}/cmake/consumer"
      -B "${CMAKE_CURRENT_BINARY_DIR}/cmake/${scenario}"
      -G "${CMAKE_GENERATOR}"
      "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
      "-DMODERN_LEVELDB_SOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DTEST_SCENARIO=${scenario}"
      "-DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=${googletest_SOURCE_DIR}"
      "-DFETCHCONTENT_SOURCE_DIR_MODERN_LEVELDB_SNAPPY=${MODERN_LEVELDB_SNAPPY_SOURCE_DIR}"
      "-DFETCHCONTENT_SOURCE_DIR_MODERN_LEVELDB_ZSTD=${MODERN_LEVELDB_ZSTD_SOURCE_DIR}"
      "-DFETCHCONTENT_SOURCE_DIR_MODERN_LEVELDB_CRC32C=${MODERN_LEVELDB_CRC32C_SOURCE_DIR}"
  )
  set_tests_properties("cmake.${scenario}" PROPERTIES LABELS cmake TIMEOUT 120)
endforeach()
unset(consumer_scenarios)

add_test(
  NAME cmake.required_tests
  COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/cmake/required-tests"
    "-DGENERATOR=${CMAKE_GENERATOR}"
    "-DCTEST_COMMAND=${CMAKE_CTEST_COMMAND}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/required_tests.cmake"
)
set_tests_properties(cmake.required_tests PROPERTIES LABELS cmake TIMEOUT 120)

add_test(
  NAME cmake.crc32c_declaration
  COMMAND "${CMAKE_COMMAND}"
    "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/cmake/crc32c_declaration"
    "-DGENERATOR=${CMAKE_GENERATOR}" "-DCOMPILER=${CMAKE_CXX_COMPILER}"
    "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
    "-DSNAPPY_SOURCE=${MODERN_LEVELDB_SNAPPY_SOURCE_DIR}"
    "-DZSTD_SOURCE=${MODERN_LEVELDB_ZSTD_SOURCE_DIR}"
    "-DCRC32C_SOURCE=${MODERN_LEVELDB_CRC32C_SOURCE_DIR}"
    -DTEST_SCENARIO=crc32c_declaration
    "-DEXPECTED_ERROR=predeclared private CRC32C dependency"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/reject_reference.cmake"
)
set_tests_properties(cmake.crc32c_declaration PROPERTIES LABELS cmake TIMEOUT 120)

set_tests_properties(cmake.dependency_shared_only PROPERTIES FIXTURES_SETUP shared_codec)
add_test(
  NAME cmake.dependency_shared_only_build
  COMMAND "${CMAKE_COMMAND}" --build
    "${CMAKE_CURRENT_BINARY_DIR}/cmake/dependency_shared_only"
    --config "$<CONFIG>" --target codec_consumer --parallel
)
set_tests_properties(
  cmake.dependency_shared_only_build
  PROPERTIES
    LABELS cmake
    FIXTURES_REQUIRED shared_codec
    RESOURCE_LOCK cmake_nested_build
    TIMEOUT 180
)

if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux" OR MODERN_LEVELDB_HAVE_WINDOWS_FILE_SYSTEM)
  add_test(
    NAME cmake.install_package
    COMMAND "${CMAKE_COMMAND}"
      "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/cmake/install_package"
      "-DGENERATOR=${CMAKE_GENERATOR}"
      "-DCOMPILER=${CMAKE_CXX_COMPILER}"
      "-DC_COMPILER=${CMAKE_C_COMPILER}"
      "-DBUILD_CONFIG=$<CONFIG>"
      "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DSNAPPY_SOURCE=${MODERN_LEVELDB_SNAPPY_SOURCE_DIR}"
      "-DZSTD_SOURCE=${MODERN_LEVELDB_ZSTD_SOURCE_DIR}"
      "-DCRC32C_SOURCE=${MODERN_LEVELDB_CRC32C_SOURCE_DIR}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/install_package.cmake"
  )
  set_tests_properties(
    cmake.install_package
    PROPERTIES
      LABELS cmake
      RESOURCE_LOCK cmake_nested_build
      TIMEOUT 300
  )
endif()

if(MODERN_LEVELDB_BUILD_EXTENDED_TESTS)
  add_subdirectory(extended)
endif()
unset(modern_leveldb_gtest_discovery_timeout)

if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_test(
    NAME cmake.benchmark_reference_collision
    COMMAND "${CMAKE_COMMAND}"
      "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/cmake/benchmark_reference_collision"
      "-DGENERATOR=${CMAKE_GENERATOR}" "-DCOMPILER=${CMAKE_CXX_COMPILER}"
      "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DSNAPPY_SOURCE=${MODERN_LEVELDB_SNAPPY_SOURCE_DIR}"
      "-DZSTD_SOURCE=${MODERN_LEVELDB_ZSTD_SOURCE_DIR}"
      "-DCRC32C_SOURCE=${MODERN_LEVELDB_CRC32C_SOURCE_DIR}"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/reject_reference.cmake"
  )
  set_tests_properties(cmake.benchmark_reference_collision PROPERTIES LABELS cmake TIMEOUT 120)
  add_test(
    NAME cmake.profiling_framework_collision
    COMMAND "${CMAKE_COMMAND}"
      "-DBINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/cmake/profiling_framework_collision"
      "-DGENERATOR=${CMAKE_GENERATOR}" "-DCOMPILER=${CMAKE_CXX_COMPILER}"
      "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DSNAPPY_SOURCE=${MODERN_LEVELDB_SNAPPY_SOURCE_DIR}"
      "-DZSTD_SOURCE=${MODERN_LEVELDB_ZSTD_SOURCE_DIR}"
      "-DCRC32C_SOURCE=${MODERN_LEVELDB_CRC32C_SOURCE_DIR}"
      -DTEST_SCENARIO=profiling_framework_collision
      "-DEXPECTED_ERROR=require their pinned Google Benchmark target"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/reject_reference.cmake"
  )
  set_tests_properties(cmake.profiling_framework_collision PROPERTIES LABELS cmake TIMEOUT 120)
endif()
