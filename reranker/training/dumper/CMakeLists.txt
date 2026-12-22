# Offline candidate dumper for the Tiny Reranker corpus. It is configured on its
# own (cmake -S reranker/training/dumper) and is not part of the product build.
cmake_minimum_required(VERSION 3.21)

project(azookeyRerankerDump LANGUAGES C CXX)

set(AZOOKEY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(AZOOKEY_BUILD_BENCH OFF CACHE BOOL "" FORCE)
set(AZOOKEY_BUILD_TSF_TIP OFF CACHE BOOL "" FORCE)
add_subdirectory(
  "${CMAKE_CURRENT_SOURCE_DIR}/../../.."
  "${CMAKE_CURRENT_BINARY_DIR}/azookey"
  EXCLUDE_FROM_ALL)

if(NOT TARGET llama)
  message(FATAL_ERROR
    "The dumper needs llama.cpp: set AZOOKEY_FETCH_LLAMA_CPP=ON or AZOOKEY_LLAMA_CPP_SOURCE_DIR.")
endif()

add_executable(azookey_reranker_dump dump_candidates.cpp)
target_link_libraries(azookey_reranker_dump
  PRIVATE
    azookey_host
    azookey_ipc
    azookey_project_options
    azookey_project_warnings)
