cmake_minimum_required(VERSION 4.0)

find_package(cmake-bare REQUIRED PATHS node_modules/cmake-bare)
find_package(cmake-fetch REQUIRED PATHS node_modules/cmake-fetch)

project(simplybare_example C CXX)

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

fetch_package("github:holepunchto/libjstl#27cb687")

add_bare_module(simplybare_example)

target_sources(
  ${simplybare_example}
  PRIVATE
    binding.cc
)

target_include_directories(
  ${simplybare_example}
  PRIVATE
    ../include
)

set_target_properties(
  ${simplybare_example}
  PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

target_link_libraries(
  ${simplybare_example}
  PRIVATE
    jstl
    Threads::Threads
)
