set(lib_build "${BINARY_DIR}/lib-build")
set(prefix "${BINARY_DIR}/prefix")
set(consumer_build "${BINARY_DIR}/consumer-build")
set(consumer_db "${BINARY_DIR}/consumer-db")

file(REMOVE_RECURSE "${lib_build}" "${prefix}" "${consumer_build}" "${consumer_db}")

set(common_args
  -G "${GENERATOR}"
  "-DCMAKE_CXX_COMPILER=${COMPILER}"
)
if(C_COMPILER)
  list(APPEND common_args "-DCMAKE_C_COMPILER=${C_COMPILER}")
endif()
if(BUILD_CONFIG)
  list(APPEND common_args "-DCMAKE_BUILD_TYPE=${BUILD_CONFIG}")
endif()

set(fetch_args)
if(SNAPPY_SOURCE)
  list(APPEND fetch_args "-DFETCHCONTENT_SOURCE_DIR_MODERN_LEVELDB_SNAPPY=${SNAPPY_SOURCE}")
endif()
if(ZSTD_SOURCE)
  list(APPEND fetch_args "-DFETCHCONTENT_SOURCE_DIR_MODERN_LEVELDB_ZSTD=${ZSTD_SOURCE}")
endif()
if(CRC32C_SOURCE)
  list(APPEND fetch_args "-DFETCHCONTENT_SOURCE_DIR_MODERN_LEVELDB_CRC32C=${CRC32C_SOURCE}")
endif()

set(config_flag)
if(BUILD_CONFIG)
  set(config_flag --config "${BUILD_CONFIG}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}"
    --fresh
    -S "${SOURCE_DIR}"
    -B "${lib_build}"
    ${common_args}
    -DMODERN_LEVELDB_INSTALL=ON
    -DMODERN_LEVELDB_BUILD_TESTS=OFF
    -DMODERN_LEVELDB_BUILD_TOOLS=OFF
    ${fetch_args}
  RESULT_VARIABLE res
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
)
if(NOT res EQUAL 0)
  message(FATAL_ERROR "Library configure failed:\n${out}\n${err}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${lib_build}" ${config_flag} --parallel
  RESULT_VARIABLE res
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
)
if(NOT res EQUAL 0)
  message(FATAL_ERROR "Library build failed:\n${out}\n${err}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --install "${lib_build}" ${config_flag} --prefix "${prefix}"
  RESULT_VARIABLE res
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
)
if(NOT res EQUAL 0)
  message(FATAL_ERROR "Library install failed:\n${out}\n${err}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}"
    --fresh
    -S "${SOURCE_DIR}/tests/cmake/install_consumer"
    -B "${consumer_build}"
    ${common_args}
    "-DCMAKE_PREFIX_PATH=${prefix}"
  RESULT_VARIABLE res
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
)
if(NOT res EQUAL 0)
  message(FATAL_ERROR "Consumer configure failed:\n${out}\n${err}")
endif()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${consumer_build}" ${config_flag} --parallel
  RESULT_VARIABLE res
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
)
if(NOT res EQUAL 0)
  message(FATAL_ERROR "Consumer build failed:\n${out}\n${err}")
endif()

set(exe_search_paths "${consumer_build}")
if(BUILD_CONFIG)
  list(PREPEND exe_search_paths "${consumer_build}/${BUILD_CONFIG}")
endif()
list(APPEND exe_search_paths
  "${consumer_build}/Debug"
  "${consumer_build}/Release"
  "${consumer_build}/RelWithDebInfo"
  "${consumer_build}/MinSizeRel"
)

find_program(
  consumer_exe
  NAMES install_consumer
  PATHS ${exe_search_paths}
  NO_DEFAULT_PATH
)
if(NOT consumer_exe)
  message(FATAL_ERROR "Installed consumer executable was not found under ${consumer_build}")
endif()

execute_process(
  COMMAND "${consumer_exe}" "${consumer_db}"
  RESULT_VARIABLE res
  OUTPUT_VARIABLE out
  ERROR_VARIABLE err
)
if(NOT res EQUAL 0)
  message(FATAL_ERROR "Installed consumer failed with exit code ${res}:\n${out}\n${err}")
endif()
