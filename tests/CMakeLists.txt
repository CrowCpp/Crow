cmake_minimum_required(VERSION 3.21)
project(crow_test)

set(CMAKE_POLICY_DEFAULT_CMP0077 new)
set(CMAKE_POLICY_WARNING_CMP0126 new)

include(${CMAKE_SOURCE_DIR}/cmake/compiler_options.cmake)
include(${CMAKE_SOURCE_DIR}/cmake/CPM.cmake)


CPMAddPackage(Catch2
  VERSION 3.15.1
  GITHUB_REPOSITORY catchorg/Catch2
  OPTIONS
  "CATCH_INSTALL_DOCS Off"
  "CATCH_INSTALL_EXTRAS Off"
  "CATCH_ENABLE_REPRODUCIBLE_BUILD Off"
)
  
enable_testing()

# list the test sources
set(TEST_SRCS
  unittest.cpp
  max_body_size_tests.cpp
  query_string_tests.cpp
  unit_tests/test_http_response.cpp
  unit_tests/test_json.cpp
  unit_tests/test_mustache.cpp
  unit_tests/test_utility.cpp
  unit_tests/test_websocket.cpp
  unit_tests/test_json.cpp
  test_ws_fragment_limit_e2e.cpp
  test_ws_payload_overflow_e2e.cpp
  test_ws_rfc6455_frame_validation_e2e.cpp
  test_ws_minheader_split_e2e.cpp
  test_ws_close_reserved_code_e2e.cpp
)

add_executable(unittest ${TEST_SRCS})
target_link_libraries(unittest Crow::Crow Catch2::Catch2WithMain)
# CMAKE_CURRENT_SOURCE_DIR (this tests/ directory), not CMAKE_SOURCE_DIR:
# when tests/ is configured as its own standalone CMake project (it declares
# its own project() above), CMAKE_SOURCE_DIR is tests/ itself, not the repo
# root the send_file test's "tests/img/..." relative paths need.
target_compile_definitions(unittest PRIVATE CROW_TEST_REPO_DIR="${CMAKE_CURRENT_SOURCE_DIR}/..")
add_warnings_optimizations(unittest)
add_sanitizer_flags(unittest)

if("${CMAKE_SYSTEM_NAME}" STREQUAL "Android")
  target_link_libraries(unittest log)
endif()

if("${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
  set_target_properties(unittest PROPERTIES COMPILE_FLAGS "--coverage -fprofile-arcs -ftest-coverage")
  target_link_libraries(unittest gcov)
endif()

if(NOT MSVC)
  # send_file's ScopedCwd (unittest.cpp) uses std::filesystem. Whether an
  # extra -lstdc++fs link is needed depends on the libstdc++ version actually
  # in use, not on the compiler identity: this also applies to Clang builds
  # that link against libstdc++ (CI covers exactly that combination). Probe
  # by actually linking and running a std::filesystem program rather than
  # gating on CMAKE_CXX_COMPILER_ID/VERSION (which only reflects GCC's own
  # version) - and rather than only compiling it: check_cxx_source_compiles
  # is compile-only, so on a GCC 8-era libstdc++ whose <filesystem> symbols
  # live in a separate libstdc++fs, the header still compiles, the probe
  # would report a false "links fine", -lstdc++fs gets skipped, and the real
  # unittest link fails later with undefined std::filesystem references.
  # check_cxx_source_runs compiles, links, and executes, so it fails exactly
  # when omitting -lstdc++fs would make unittest's own link fail too.
  include(CheckCXXSourceRuns)
  set(CMAKE_REQUIRED_FLAGS "-std=c++17")
  check_cxx_source_runs("
    #include <filesystem>
    int main() { return std::filesystem::path(\".\").empty() ? 1 : 0; }
  " CROW_FILESYSTEM_LINKS_WITHOUT_STDCXXFS)
  unset(CMAKE_REQUIRED_FLAGS)
  if(NOT CROW_FILESYSTEM_LINKS_WITHOUT_STDCXXFS)
    target_link_libraries(unittest stdc++fs)
  endif()
endif()

add_subdirectory(template)
add_subdirectory(multi_file)
add_subdirectory(external_definition)
if(NOT MSVC)
  if (CROW_ENABLE_SSL)
    add_subdirectory(ssl)
  endif()
endif()
add_subdirectory(img)
