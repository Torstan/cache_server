cmake_minimum_required(VERSION 3.16)
project(cache_server LANGUAGES C CXX ASM)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CheckCXXCompilerFlag)
include(CheckCXXSymbolExists)

option(CACHE_SERVER_USE_JEMALLOC "Link bundled jemalloc when available" OFF)
option(CACHE_SERVER_WERROR "Treat compiler warnings as errors on project targets" ON)
option(CACHE_SERVER_HARDEN "Enable low-overhead production stdlib hardening and stack zero-init" ON)
option(CACHE_SERVER_TRAP_UB "Enable deterministic traps on selected UB checks in Release builds" OFF)
option(CACHE_SERVER_DEBUG_STL "Enable Debug STL checks (iterator invalidation and comparators)" OFF)
option(CACHE_SERVER_COVERAGE "Enable Clang source-based code coverage" OFF)
set(CACHE_SERVER_SANITIZER "none" CACHE STRING
  "Sanitizer mode: none, asan, ubsan, asan_ubsan, tsan, integer")
set_property(CACHE CACHE_SERVER_SANITIZER PROPERTY STRINGS
  none asan ubsan asan_ubsan tsan integer)

check_cxx_symbol_exists(_LIBCPP_VERSION "version" CACHE_SERVER_USING_LIBCPP)
check_cxx_compiler_flag(-ftrivial-auto-var-init=zero CACHE_HAS_TRIVIAL_AUTO_VAR_INIT)
check_cxx_compiler_flag(-fstack-protector-strong CACHE_HAS_STACK_PROTECTOR_STRONG)
check_cxx_compiler_flag(-fstrict-flex-arrays=3 CACHE_HAS_STRICT_FLEX_ARRAYS)

if(CACHE_SERVER_DEBUG_STL)
  if(CACHE_SERVER_USE_JEMALLOC)
    message(FATAL_ERROR
      "CACHE_SERVER_USE_JEMALLOC=ON cannot be combined with CACHE_SERVER_DEBUG_STL=ON.")
  endif()
  if(NOT CACHE_SERVER_SANITIZER STREQUAL "none")
    message(FATAL_ERROR
      "CACHE_SERVER_DEBUG_STL=ON cannot be combined with CACHE_SERVER_SANITIZER=${CACHE_SERVER_SANITIZER}.")
  endif()
  if(CACHE_SERVER_USING_LIBCPP)
    add_compile_definitions(_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_DEBUG)
  else()
    # _GLIBCXX_DEBUG alters container ABI, so it must be enabled uniformly across all TUs.
    add_compile_definitions(_GLIBCXX_DEBUG)
  endif()
endif()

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
  elseif(CACHE_SERVER_SANITIZER STREQUAL "integer")
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      message(FATAL_ERROR
        "CACHE_SERVER_SANITIZER=integer requires Clang.")
    endif()
    set(CACHE_SANITIZER_FLAGS
      -fsanitize=integer
      -fno-sanitize-recover=all
      -fno-omit-frame-pointer
      "-fsanitize-ignorelist=${CMAKE_CURRENT_SOURCE_DIR}/scripts/sanitizer_integer_ignorelist.txt")
  else()
    message(FATAL_ERROR
      "Unsupported CACHE_SERVER_SANITIZER='${CACHE_SERVER_SANITIZER}'. "
      "Expected one of: none, asan, ubsan, asan_ubsan, tsan, integer.")
  endif()
  foreach(san_flag IN LISTS CACHE_SANITIZER_FLAGS)
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:${san_flag}>)
  endforeach()
  add_link_options(${CACHE_SANITIZER_FLAGS})
endif()

if(CACHE_SERVER_COVERAGE)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "CACHE_SERVER_COVERAGE=ON requires Clang.")
  endif()
  if(NOT CACHE_SERVER_SANITIZER STREQUAL "none")
    message(FATAL_ERROR
      "CACHE_SERVER_COVERAGE=ON cannot be combined with CACHE_SERVER_SANITIZER=${CACHE_SERVER_SANITIZER}.")
  endif()
  if(CACHE_SERVER_DEBUG_STL)
    message(FATAL_ERROR
      "CACHE_SERVER_COVERAGE=ON cannot be combined with CACHE_SERVER_DEBUG_STL=ON.")
  endif()
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-instr-generate>
                      $<$<COMPILE_LANGUAGE:C,CXX>:-fcoverage-mapping>)
  add_link_options(-fprofile-instr-generate -fcoverage-mapping)
endif()

add_library(cache_warnings INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(cache_warnings INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Wcast-qual
    -Wcast-align
    -Wold-style-cast
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wformat=2
    -Wimplicit-fallthrough
    -Wnull-dereference
    -Wundef
  )
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(cache_warnings INTERFACE
      -Wthread-safety
      -Wdangling
      -Wdangling-gsl
      -Wshorten-64-to-32
    )
  endif()
  if(CACHE_SERVER_WERROR)
    target_compile_options(cache_warnings INTERFACE -Werror)
  endif()
endif()

add_library(cache_hardening INTERFACE)
if(CACHE_SERVER_HARDEN AND CACHE_SERVER_SANITIZER STREQUAL "none" AND NOT CACHE_SERVER_DEBUG_STL)
  if(CACHE_SERVER_USING_LIBCPP)
    target_compile_definitions(cache_hardening INTERFACE
      _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_definitions(cache_hardening INTERFACE _GLIBCXX_ASSERTIONS)
  endif()
  if(CACHE_HAS_TRIVIAL_AUTO_VAR_INIT)
    target_compile_options(cache_hardening INTERFACE -ftrivial-auto-var-init=zero)
  endif()
  if(CACHE_HAS_STACK_PROTECTOR_STRONG)
    target_compile_options(cache_hardening INTERFACE -fstack-protector-strong)
  endif()
  if(CACHE_HAS_STRICT_FLEX_ARRAYS)
    target_compile_options(cache_hardening INTERFACE -fstrict-flex-arrays=3)
  endif()
  if(UNIX AND NOT APPLE)
    set(CACHE_OPT_CONFIG "$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>,$<CONFIG:MinSizeRel>>")
    target_compile_options(cache_hardening INTERFACE
      "$<${CACHE_OPT_CONFIG}:-U_FORTIFY_SOURCE>"
      "$<${CACHE_OPT_CONFIG}:-D_FORTIFY_SOURCE=3>")
  endif()
endif()
if(CACHE_SERVER_TRAP_UB AND CACHE_SERVER_SANITIZER STREQUAL "none")
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(cache_hardening INTERFACE
      -fsanitize=bounds,shift,integer-divide-by-zero,null,unreachable
      -fsanitize-trap=bounds,shift,integer-divide-by-zero,null,unreachable)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    target_compile_options(cache_hardening INTERFACE
      -fsanitize=bounds,shift,integer-divide-by-zero,null,unreachable
      -fsanitize-undefined-trap-on-error)
  endif()
endif()

if(UNIX AND NOT APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
   CMAKE_VERSION VERSION_GREATER_EQUAL "3.19")
  # thirdparty/libco appends GCC-style -export-dynamic on Linux; Clang requires -rdynamic.
  set(_libco_clang_fix "${CMAKE_CURRENT_BINARY_DIR}/libco_clang_link_fix.cmake")
  file(WRITE "${_libco_clang_fix}"
    "function(_cache_fix_libco_linker_flags)\n"
    "  string(REPLACE \"-export-dynamic\" \"-rdynamic\" CMAKE_EXE_LINKER_FLAGS \"\${CMAKE_EXE_LINKER_FLAGS}\")\n"
    "  set(CMAKE_EXE_LINKER_FLAGS \"\${CMAKE_EXE_LINKER_FLAGS}\" PARENT_SCOPE)\n"
    "endfunction()\n"
    "cmake_language(DEFER CALL _cache_fix_libco_linker_flags)\n")
  set(CMAKE_PROJECT_libco_INCLUDE "${_libco_clang_fix}")
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # thirdparty/libco headers trigger GCC 13 -Wshadow / -Wnull-dereference under its own -Werror;
  # keep project targets at full -Werror while isolating the thirdparty submodule.
  set(LIBCO_WERROR OFF CACHE BOOL "Disable thirdparty/libco -Werror under GCC" FORCE)
endif()
add_subdirectory(thirdparty/libco)

foreach(_libco_unused
        colib_shared
        example_cond
        example_echocli
        example_echosvr
        example_poll
        example_setenv
        example_thread)
  if(TARGET ${_libco_unused})
    set_target_properties(${_libco_unused} PROPERTIES EXCLUDE_FROM_ALL TRUE)
  endif()
endforeach()

if(UNIX AND NOT APPLE AND
   CACHE_SERVER_SANITIZER MATCHES "^(asan|asan_ubsan|ubsan|tsan)$" AND
   TARGET test_runtime_boundaries)
  # thirdparty/libco's internal test_runtime_boundaries is incompatible with Linux
  # ASan/UBSan/TSan (un-annotated assembly fiber stacks during exception unwinding,
  # deliberate nullptr calls against glibc __nonnull, and custom global operator new
  # colliding with static libclang_rt.tsan_cxx plus close() interposition).
  # Keep it enabled on Linux Release/Trap/Integer and all macOS builds; exclude only
  # this thirdparty test target on Linux ASan/UBSan/TSan without weakening any
  # cache_server target or test.
  set_target_properties(test_runtime_boundaries PROPERTIES EXCLUDE_FROM_ALL TRUE)
  set_tests_properties(test_runtime_boundaries DIRECTORY thirdparty/libco PROPERTIES DISABLED TRUE)
endif()

file(GLOB_RECURSE CACHE_CORE_SRCS CONFIGURE_DEPENDS src/*.cpp)
list(FILTER CACHE_CORE_SRCS EXCLUDE REGEX ".*/main\\.cpp$")

file(GLOB CONN_UTIL_SRCS CONFIGURE_DEPENDS
  thirdparty/cpp_util/conn_util/src/*.cpp)

add_library(conn_util STATIC ${CONN_UTIL_SRCS})
target_include_directories(conn_util SYSTEM PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cpp_util/conn_util/include
)

add_library(cache_core STATIC ${CACHE_CORE_SRCS})

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  set_source_files_properties(
    src/repl/repl_frame.cpp
    src/cache/binlog.cpp
    src/common/parse_utils.cpp
    src/common/glob_match.cpp
    PROPERTIES COMPILE_OPTIONS "-Wunsafe-buffer-usage")
endif()

target_include_directories(cache_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_include_directories(cache_core SYSTEM PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cpp_util/immutable_container/include
  ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/libco
)

target_link_libraries(cache_core PUBLIC conn_util colib_static pthread dl)
target_link_libraries(cache_core PRIVATE cache_warnings cache_hardening)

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
list(FILTER CACHE_TEST_SRCS EXCLUDE REGEX ".*/server_lifecycle_test\\.cpp$")
add_executable(cache_tests tests/test_harness.cpp ${CACHE_TEST_SRCS})
target_link_libraries(cache_tests PRIVATE cache_core cache_warnings cache_hardening)
target_include_directories(cache_tests PRIVATE tests)
target_include_directories(cache_tests SYSTEM PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cpp_util/redis/include
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/server_lifecycle_test.cpp")
  add_executable(server_lifecycle_test tests/server_lifecycle_test.cpp)
  target_link_libraries(server_lifecycle_test PRIVATE cache_core cache_warnings cache_hardening)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")
  add_executable(cache_server src/main.cpp)
  target_link_libraries(cache_server PRIVATE cache_core cache_warnings cache_hardening)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/formal/repl_expire_chaos_test.cpp")
  add_executable(repl_expire_chaos_test EXCLUDE_FROM_ALL
    tests/formal/repl_expire_chaos_test.cpp)
  target_link_libraries(repl_expire_chaos_test PRIVATE cache_core cache_warnings cache_hardening)
  target_include_directories(repl_expire_chaos_test PRIVATE tests)
  target_include_directories(repl_expire_chaos_test SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cpp_util/redis/include
  )
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/formal/fuzz_public_contracts.cpp")
  # Compile-check the fuzz harness under project warnings and include it in compile_commands.json
  # so clang-tidy inspects it alongside src/ and tests/.
  add_library(fuzz_public_contracts_obj OBJECT tests/formal/fuzz_public_contracts.cpp)
  target_link_libraries(fuzz_public_contracts_obj PRIVATE cache_core cache_warnings cache_hardening)
  target_include_directories(fuzz_public_contracts_obj PRIVATE tests)
  target_include_directories(fuzz_public_contracts_obj SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/cpp_util/redis/include
  )
endif()

enable_testing()
add_test(NAME cache_tests COMMAND cache_tests)
if(TARGET server_lifecycle_test)
  add_test(NAME server_lifecycle_test COMMAND server_lifecycle_test)
endif()
find_program(BASH_EXECUTABLE bash)
if(NOT BASH_EXECUTABLE)
  message(FATAL_ERROR "bash is required to run shell integration tests")
endif()
set(_cache_is_base_build FALSE)
if(CACHE_SERVER_SANITIZER STREQUAL "none" AND NOT CACHE_SERVER_TRAP_UB AND
   NOT CACHE_SERVER_DEBUG_STL AND NOT CACHE_SERVER_COVERAGE)
  set(_cache_is_base_build TRUE)
endif()
if(_cache_is_base_build AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/lint_self_test.sh")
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
if(TARGET cache_server AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/replication_fault_test.py")
  add_test(NAME replication_fault_test
           COMMAND python3 -B
                   "${CMAKE_CURRENT_SOURCE_DIR}/tests/replication_fault_test.py"
                   "$<TARGET_FILE:cache_server>")
endif()
if(TARGET cache_server AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/replication_adversarial_test.py")
  add_test(NAME replication_adversarial_test
           COMMAND python3 -B
                   "${CMAKE_CURRENT_SOURCE_DIR}/tests/replication_adversarial_test.py"
                   "$<TARGET_FILE:cache_server>")
endif()
if(_cache_is_base_build)
  add_test(NAME compare_cache_servers_test
           COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_cache_servers_test.py")
endif()

if(CACHE_SERVER_SANITIZER STREQUAL "asan" OR CACHE_SERVER_SANITIZER STREQUAL "asan_ubsan")
  # Pure C++ unit tests do not perform libco assembly stack switches and keep UAR detection enabled.
  set_tests_properties(cache_tests PROPERTIES
    ENVIRONMENT "ASAN_OPTIONS=halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=1")
  foreach(libco_test server_lifecycle_test redis_unit_tests server_io_test replication_integration replication_fault_test replication_adversarial_test)
    if(TEST ${libco_test})
      set_tests_properties(${libco_test} PROPERTIES
        ENVIRONMENT "ASAN_OPTIONS=halt_on_error=1:abort_on_error=0:detect_stack_use_after_return=0")
    endif()
  endforeach()
endif()
