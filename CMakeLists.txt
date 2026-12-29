cmake_minimum_required(VERSION 3.16)
project(cache_server LANGUAGES C CXX ASM)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(CACHE_SERVER_USE_JEMALLOC "Link bundled jemalloc when available" OFF)
option(CACHE_SERVER_WERROR "Treat compiler warnings as errors on project targets" ON)
set(CACHE_SERVER_SANITIZER "none" CACHE STRING
  "Sanitizer mode: none, asan, ubsan, asan_ubsan, tsan")
set_property(CACHE CACHE_SERVER_SANITIZER PROPERTY STRINGS
  none asan ubsan asan_ubsan tsan)

if(NOT CACHE_SERVER_SANITIZER STREQUAL "none")
  if(CACHE_SERVER_USE_JEMALLOC)
    message(FATAL_ERROR
      "CACHE_SERVER_USE_JEMALLOC=ON cannot be combined with CACHE_SERVER_SANITIZER=${CACHE_SERVER_SANITIZER}.")
  endif()
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    message(FATAL_ERROR
      "CACHE_SERVER_SANITIZER=${CACHE_SERVER_SANITIZER} requires Clang or GCC.")
  endif()
  if(CACHE_SERVER_SANITIZER STREQUAL "asan")
    set(CACHE_SANITIZER_FLAGS -fsanitize=address -fno-omit-frame-pointer)
  elseif(CACHE_SERVER_SANITIZER STREQUAL "ubsan")
    set(CACHE_SANITIZER_FLAGS -fsanitize=undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  elseif(CACHE_SERVER_SANITIZER STREQUAL "asan_ubsan")
    set(CACHE_SANITIZER_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  elseif(CACHE_SERVER_SANITIZER STREQUAL "tsan")
    set(CACHE_SANITIZER_FLAGS -fsanitize=thread -fno-omit-frame-pointer)
  else()
    message(FATAL_ERROR
      "Unsupported CACHE_SERVER_SANITIZER='${CACHE_SERVER_SANITIZER}'. "
      "Expected one of: none, asan, ubsan, asan_ubsan, tsan.")
  endif()
  foreach(san_flag IN LISTS CACHE_SANITIZER_FLAGS)
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:${san_flag}>)
  endforeach()
  add_link_options(${CACHE_SANITIZER_FLAGS})
endif()

add_library(cache_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(cache_warnings INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wformat=2
    -Wimplicit-fallthrough
    -Wnull-dereference
    -Wundef
  )
  if(CACHE_SERVER_WERROR)
    target_compile_options(cache_warnings INTERFACE -Werror)
  endif()
endif()

add_subdirectory(thirdparty/libco)

file(GLOB_RECURSE CACHE_CORE_SRCS CONFIGURE_DEPENDS src/*.cpp)
list(FILTER CACHE_CORE_SRCS EXCLUDE REGEX ".*/main\\.cpp$")

file(GLOB CONN_UTIL_SRCS CONFIGURE_DEPENDS
  thirdparty/cpp_util/conn_util/src/*.cpp)

add_library(conn_util STATIC ${CONN_UTIL_SRCS})
target_include_directories(conn_util SYSTEM PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cpp_util/conn_util/include
)

add_library(cache_core STATIC ${CACHE_CORE_SRCS})

target_include_directories(cache_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_include_directories(cache_core SYSTEM PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cpp_util/redis/include
  ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cpp_util/immutable_container/include
  ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/libco
)

target_link_libraries(cache_core PUBLIC conn_util colib_static pthread dl)
target_link_libraries(cache_core PRIVATE cache_warnings)

if(CACHE_SERVER_USE_JEMALLOC)
  set(JEMALLOC_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/jemalloc)
  set(JEMALLOC_INCLUDE_DIR ${JEMALLOC_ROOT}/obj/include)
  set(JEMALLOC_STATIC_LIB ${JEMALLOC_ROOT}/obj/lib/libjemalloc.a)
  if(NOT EXISTS "${JEMALLOC_STATIC_LIB}")
    message(FATAL_ERROR
      "CACHE_SERVER_USE_JEMALLOC=ON requires ${JEMALLOC_STATIC_LIB}. "
      "Build jemalloc first or configure with CACHE_SERVER_USE_JEMALLOC=OFF.")
  endif()
  target_include_directories(cache_core SYSTEM PUBLIC ${JEMALLOC_INCLUDE_DIR})
  target_link_libraries(cache_core PUBLIC
    -Wl,--whole-archive ${JEMALLOC_STATIC_LIB} -Wl,--no-whole-archive)
endif()

file(GLOB CACHE_TEST_SRCS CONFIGURE_DEPENDS tests/*_test.cpp)
add_executable(cache_tests tests/test_harness.cpp ${CACHE_TEST_SRCS})
target_link_libraries(cache_tests PRIVATE cache_core cache_warnings)
target_include_directories(cache_tests PRIVATE tests)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
  add_executable(cache_server src/main.cpp)
  target_link_libraries(cache_server PRIVATE cache_core cache_warnings)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/formal/repl_expire_chaos_test.cpp")
  add_executable(repl_expire_chaos_test EXCLUDE_FROM_ALL
    tests/formal/repl_expire_chaos_test.cpp)
  target_link_libraries(repl_expire_chaos_test PRIVATE cache_core cache_warnings)
  target_include_directories(repl_expire_chaos_test PRIVATE tests)
endif()

enable_testing()
add_test(NAME cache_tests COMMAND cache_tests)
find_program(BASH_EXECUTABLE bash)
if(NOT BASH_EXECUTABLE)
  message(FATAL_ERROR "bash is required to run shell integration tests")
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/lint_self_test.sh")
  add_test(NAME lint_self_test
           COMMAND "${BASH_EXECUTABLE}"
                   "${CMAKE_CURRENT_SOURCE_DIR}/tests/lint_self_test.sh")
endif()
if(TARGET cache_server)
  add_test(NAME redis_unit_tests
           COMMAND "${BASH_EXECUTABLE}"
                   "${CMAKE_CURRENT_SOURCE_DIR}/tests/redis/run_local_unit_tests.sh"
                   "$<TARGET_FILE:cache_server>")
  add_test(NAME server_io_test
           COMMAND python3 -B
                   "${CMAKE_CURRENT_SOURCE_DIR}/tests/server_io_test.py"
                   "$<TARGET_FILE:cache_server>")
endif()
if(TARGET cache_server AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/replication_integration_test.sh")
  add_test(NAME replication_integration
           COMMAND "${BASH_EXECUTABLE}"
                   "${CMAKE_CURRENT_SOURCE_DIR}/tests/replication_integration_test.sh"
                   "$<TARGET_FILE:cache_server>")
endif()
add_test(NAME compare_cache_servers_test
         COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_cache_servers_test.py")
