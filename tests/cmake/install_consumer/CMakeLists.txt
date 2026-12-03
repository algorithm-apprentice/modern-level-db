cmake_minimum_required(VERSION 3.25)
project(modern_leveldb_install_consumer LANGUAGES CXX)

find_package(modern_leveldb CONFIG REQUIRED)

add_executable(install_consumer main.cc)
target_link_libraries(install_consumer PRIVATE modern_leveldb::modern_leveldb)
