cmake_minimum_required(VERSION 3.24)
project(l3_lob LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

list(APPEND CMAKE_PREFIX_PATH
  "/opt/homebrew/opt/openssl@3"
  "/opt/homebrew/opt/zstd"
)

include(FetchContent)
FetchContent_Declare(
  databento
  GIT_REPOSITORY https://github.com/databento/databento-cpp
  GIT_TAG v0.70.0
)
set(DATABENTO_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(DATABENTO_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(databento)

add_executable(test_lob tests/test_lob.cpp)
target_include_directories(test_lob PRIVATE include)
target_compile_options(test_lob PRIVATE -O2 -Wall -Wextra -Werror)

add_executable(dbn_pipeline src/dbn_pipeline.cpp)
target_include_directories(dbn_pipeline PRIVATE include)
target_link_libraries(dbn_pipeline PRIVATE databento::databento)
target_compile_options(dbn_pipeline PRIVATE -O2 -Wall -Wextra)
