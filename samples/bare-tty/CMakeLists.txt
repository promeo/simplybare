cmake_minimum_required(VERSION 4.0)

find_package(cmake-bare REQUIRED PATHS node_modules/cmake-bare)
find_package(cmake-fetch REQUIRED PATHS node_modules/cmake-fetch)

project(bare_tty C CXX)

fetch_package("github:holepunchto/libjstl#27cb687")

add_bare_module(bare_tty)

target_sources(
  ${bare_tty}
  PRIVATE
    binding.cc
)

target_include_directories(
  ${bare_tty}
  PRIVATE
    ../../include
)

set_target_properties(
  ${bare_tty}
  PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

target_link_libraries(
  ${bare_tty}
  PRIVATE
    jstl
)
