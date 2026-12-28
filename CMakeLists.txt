cmake_minimum_required(VERSION 3.28)

project(hydrogen
  VERSION 1.0.0
  DESCRIPTION "A strict, deterministic gatekeeper for C and C++ header guards and macro hygiene"
  HOMEPAGE_URL "https://undefinden.com"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No C++20 modules: no scan step, and a compilation database whose commands
# compile alone (hydrogen check --build reads it).
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# The update channel: the https:// address of the document that names the
# latest release, and the GitHub repository, as owner/name, whose release
# downloads are the only ones it may name. Undefinden's releases set them to
# https://api.github.com/repos/Undefinden/Hydrogen/releases/latest
# and Undefinden/Hydrogen, spelled as GitHub spells it: addresses are compared
# byte for byte. With either empty, the build has no update channel and
# `hydrogen update` refuses (exit 2) rather than guess one.
set(HYDROGEN_UPDATE_URL "" CACHE STRING "https:// address of the document hydrogen update reads")
set(HYDROGEN_UPDATE_REPO "" CACHE STRING "GitHub owner/name whose release downloads hydrogen update takes")

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  message(FATAL_ERROR "Hydrogen builds with GCC or Clang: its warning flags are theirs.")
endif()

set(HYDROGEN_WARNINGS -Wall -Wextra -Werror -Wpedantic)

# Reproducible builds: the same source gives the same bytes, wherever it is
# checked out and whenever it is built. Paths of the source and build trees
# are mapped away (they reach __FILE__ and std::source_location), and on
# Windows the linker leaves the PE header's time stamp at zero.
add_compile_options(
  -ffile-prefix-map=${CMAKE_SOURCE_DIR}=.
  -ffile-prefix-map=${CMAKE_BINARY_DIR}=build)
if(WIN32)
  add_link_options(-Wl,--no-insert-timestamp)
endif()

set(HYDROGEN_CORE_SOURCES
  src/sha256.cpp
  src/json.cpp
  src/platform.cpp
  src/lexer.cpp
  src/engine.cpp
  src/tree.cpp
  src/process.cpp
  src/build.cpp
  src/yaml.cpp
  src/repair.cpp
  src/interact.cpp
  src/decision.cpp
  src/receipt.cpp
  src/updater.cpp)

# What every target built from the core sources needs.
function(hydrogen_core_settings target scope)
  target_include_directories(${target} ${scope} include)
  target_compile_definitions(${target} ${scope}
    HYDROGEN_VERSION="${PROJECT_VERSION}"
    HYDROGEN_UPDATE_URL="${HYDROGEN_UPDATE_URL}"
    HYDROGEN_UPDATE_REPO="${HYDROGEN_UPDATE_REPO}")
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR MINGW)
    # libstdc++ keeps std::print's terminal support (and other C++23 parts
    # still marked experimental) in its own libstdc++exp: the standard
    # library's, not a dependency.
    target_link_libraries(${target} ${scope} stdc++exp)
  endif()
  # The build runner compiles units on threads: the platform's thread
  # runtime (winpthreads under MinGW, which Clang's driver does not add
  # by itself).
  find_package(Threads REQUIRED)
  target_link_libraries(${target} ${scope} Threads::Threads)
  if(MINGW)
    target_link_options(${target} ${scope} -pthread)
  endif()
  if(WIN32)
    # Parts of Windows itself: WinHTTP for the update channel, shell32 for
    # the command line in UTF-16.
    target_link_libraries(${target} ${scope} winhttp shell32)
    target_compile_definitions(${target} ${scope} UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
  endif()
endfunction()

add_library(hydrogen_core STATIC ${HYDROGEN_CORE_SOURCES})
target_compile_options(hydrogen_core PRIVATE ${HYDROGEN_WARNINGS} -O3)
hydrogen_core_settings(hydrogen_core PUBLIC)

add_executable(hydrogen src/main.cpp)
target_link_libraries(hydrogen PRIVATE hydrogen_core)
target_compile_options(hydrogen PRIVATE ${HYDROGEN_WARNINGS} -O3)
if(MINGW)
  # One self-contained executable: no libstdc++ or libgcc DLLs beside it.
  # -pthread puts MinGW's own threads runtime (winpthreads) where a static
  # link needs it: GCC's driver does that by itself, Clang's does not.
  target_link_options(hydrogen PRIVATE -static -pthread)
endif()

enable_testing()

add_executable(hydrogen_tests tests/test_main.cpp)
target_link_libraries(hydrogen_tests PRIVATE hydrogen_core)
target_compile_options(hydrogen_tests PRIVATE ${HYDROGEN_WARNINGS} -O3)
if(MINGW)
  target_link_options(hydrogen_tests PRIVATE -static -pthread)
endif()
add_test(NAME unit COMMAND hydrogen_tests)

# The fuzzer: the core compiled again with libstdc++'s run-time checks on
# every index into a span, string_view or vector, so a read out of bounds
# stops it rather than passing quietly.
add_executable(hydrogen_fuzz tests/fuzz_main.cpp ${HYDROGEN_CORE_SOURCES})
hydrogen_core_settings(hydrogen_fuzz PRIVATE)
target_compile_options(hydrogen_fuzz PRIVATE ${HYDROGEN_WARNINGS} -O2)
target_compile_definitions(hydrogen_fuzz PRIVATE _GLIBCXX_ASSERTIONS)
if(MINGW AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  target_link_options(hydrogen_fuzz PRIVATE -static -pthread)
endif()
# With Clang, the fuzzer links libstdc++ as a DLL: Clang's copy of
# basic_string::_M_replace_cold under _GLIBCXX_ASSERTIONS is not a COMDAT and
# clashes with the static library's. The DLL is the toolchain's own; run the
# Clang-built fuzzer with the toolchain's bin directory on PATH.
set(HYDROGEN_FUZZ_ROUNDS 1000000 CACHE STRING "Inputs the fuzz test runs, twice")
add_test(NAME fuzz
  COMMAND ${CMAKE_COMMAND}
    -DFUZZ=$<TARGET_FILE:hydrogen_fuzz>
    -DROUNDS=${HYDROGEN_FUZZ_ROUNDS}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_fuzz.cmake)
set_tests_properties(fuzz PROPERTIES TIMEOUT 1800)

# The command line, end to end: each case writes its fixture into the build
# tree, runs hydrogen on it, and holds its exit code, and for some the files
# it leaves.
function(hydrogen_cli_test name expect)
  add_test(NAME cli_${name}
    COMMAND ${CMAKE_COMMAND}
      -DHYDROGEN=$<TARGET_FILE:hydrogen>
      -DCASE=${name}
      -DEXPECT=${expect}
      -DWORK=${CMAKE_CURRENT_BINARY_DIR}/cli_work
      ${ARGN}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_cli.cmake)
endfunction()

# Two clean builds in two directories, the same bytes. It builds the project
# twice, so it is the slowest test.
add_test(NAME reproducible
  COMMAND ${CMAKE_COMMAND}
    -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}
    -DWORK=${CMAKE_CURRENT_BINARY_DIR}/repro_work
    -DGENERATOR=${CMAKE_GENERATOR}
    -DCXX=${CMAKE_CXX_COMPILER}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_reproducible.cmake)
set_tests_properties(reproducible PROPERTIES TIMEOUT 900)

hydrogen_cli_test(clean_header 0)
hydrogen_cli_test(fix_noninteractive 2)
hydrogen_cli_test(fix_accept 1 -DINPUT=0)
hydrogen_cli_test(fix_deny 2 -DINPUT=1)
hydrogen_cli_test(accept_everytime 1 -DINPUT=2)
hydrogen_cli_test(ask_for_changes 2 -DINPUT=3)
hydrogen_cli_test(suppressed_no_prompt 0 -DINPUT=1)
hydrogen_cli_test(unguarded_report_only 2)
hydrogen_cli_test(refused_unbalanced 2)
hydrogen_cli_test(usage_error 3)
hydrogen_cli_test(verify_roundtrip 0)
hydrogen_cli_test(verify_tampered 2)
hydrogen_cli_test(update_usage 3)
# Only without a channel: with one, `hydrogen update` would use the network.
if(HYDROGEN_UPDATE_URL STREQUAL "" OR HYDROGEN_UPDATE_REPO STREQUAL "")
  hydrogen_cli_test(update_without_channel 2)
endif()
hydrogen_cli_test(unicode_path 0)
hydrogen_cli_test(size_at_limit 0)
hydrogen_cli_test(size_over_limit 2)
hydrogen_cli_test(links_not_followed 0)
hydrogen_cli_test(crlf_accept 1)
hydrogen_cli_test(answers_retry 1)
hydrogen_cli_test(answers_end 2)
hydrogen_cli_test(hp_endif_accept 1)
hydrogen_cli_test(hp_newline_accept 1)
hydrogen_cli_test(hp_newline_crlf 1)
hydrogen_cli_test(hp_report_only 2)
hydrogen_cli_test(hl_mixed_accept 1)
hydrogen_cli_test(ht_case_accept 1)
hydrogen_cli_test(ht_shared_guard 2)
hydrogen_cli_test(all_branches_on 2)
hydrogen_cli_test(all_branches_off 0)

# --build, end to end, with real compilers: GCC and Clang where they are found
# (the WinLibs packages winget installs, or on PATH). A compiler not found
# leaves its cases out; the unit tests cover the parts that need none.
file(GLOB HYDROGEN_GCC_HINTS "$ENV{LOCALAPPDATA}/Microsoft/WinGet/Packages/BrechtSanders.WinLibs.POSIX.UCRT_*/mingw64/bin")
file(GLOB HYDROGEN_LLVM_HINTS "$ENV{LOCALAPPDATA}/Microsoft/WinGet/Packages/BrechtSanders.WinLibs.POSIX.UCRT.LLVM_*/mingw64/bin")
find_program(HYDROGEN_TEST_GXX NAMES g++ HINTS ${HYDROGEN_GCC_HINTS})
find_program(HYDROGEN_TEST_CLANGXX NAMES clang++ HINTS ${HYDROGEN_LLVM_HINTS})
if(HYDROGEN_TEST_GXX)
  foreach(c IN ITEMS gcc_include:1 gcc_warning:1 codegen_same:1 codegen_refused:2 error_report:2 refused_rsp:2
                     no_units:2 file_target:3 dir_inside:0)
    string(REPLACE ":" ";" pair "${c}")
    list(GET pair 0 name)
    list(GET pair 1 code)
    hydrogen_cli_test(build_${name} ${code} -DGXX=${HYDROGEN_TEST_GXX})
    set_tests_properties(cli_build_${name} PROPERTIES TIMEOUT 600)
  endforeach()
endif()
if(HYDROGEN_TEST_CLANGXX)
  hydrogen_cli_test(build_clang_repairs 1 -DCLANGXX=${HYDROGEN_TEST_CLANGXX})
  set_tests_properties(cli_build_clang_repairs PROPERTIES TIMEOUT 600)
endif()
# hydrogen repair and hydrogen undo, end to end (tests/run_repair.cmake).
find_program(HYDROGEN_TEST_CAR NAMES clang-apply-replacements HINTS ${HYDROGEN_LLVM_HINTS})
function(hydrogen_repair_test name expect)
  add_test(NAME cli_${name}
    COMMAND ${CMAKE_COMMAND}
      -DHYDROGEN=$<TARGET_FILE:hydrogen>
      -DCASE=${name}
      -DEXPECT=${expect}
      -DWORK=${CMAKE_CURRENT_BINARY_DIR}/cli_work
      ${ARGN}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_repair.cmake)
  set_tests_properties(cli_${name} PROPERTIES TIMEOUT 900)
endfunction()
if(HYDROGEN_TEST_GXX)
  foreach(c IN ITEMS repair_fix:0 repair_session:1 repair_ambiguous_fix:2 repair_ambiguous_pick:1 repair_quit:2
                     repair_quit_cancelled:1 repair_input_ends:2 repair_write_word:2 repair_report:2
                     repair_undo_changed:2 repair_usage:3)
    string(REPLACE ":" ";" pair "${c}")
    list(GET pair 0 name)
    list(GET pair 1 code)
    hydrogen_repair_test(${name} ${code} -DGXX=${HYDROGEN_TEST_GXX})
  endforeach()
  if(HYDROGEN_TEST_CAR)
    hydrogen_repair_test(repair_export 1 -DGXX=${HYDROGEN_TEST_GXX} -DCAR=${HYDROGEN_TEST_CAR})
  else()
    hydrogen_repair_test(repair_export 1 -DGXX=${HYDROGEN_TEST_GXX})
  endif()
endif()
if(HYDROGEN_TEST_CLANGXX)
  hydrogen_repair_test(repair_clang_fix 0 -DCLANGXX=${HYDROGEN_TEST_CLANGXX})
endif()
# --tidy: clang-tidy from the same LLVM package, or on PATH.
find_program(HYDROGEN_TEST_CLANG_TIDY NAMES clang-tidy HINTS ${HYDROGEN_LLVM_HINTS})
if(HYDROGEN_TEST_GXX)
  hydrogen_cli_test(build_tidy_needs_build 3)
  hydrogen_cli_test(build_tidy_not_tidy 2 -DGXX=${HYDROGEN_TEST_GXX})
  set_tests_properties(cli_build_tidy_not_tidy PROPERTIES TIMEOUT 600)
endif()
if(HYDROGEN_TEST_GXX AND HYDROGEN_TEST_CLANG_TIDY)
  foreach(c IN ITEMS codegen_refused:2 newlines:2 unit_error:2)
    string(REPLACE ":" ";" pair "${c}")
    list(GET pair 0 name)
    list(GET pair 1 code)
    hydrogen_cli_test(build_tidy_${name} ${code} -DGXX=${HYDROGEN_TEST_GXX} -DTIDY=${HYDROGEN_TEST_CLANG_TIDY})
    set_tests_properties(cli_build_tidy_${name} PROPERTIES TIMEOUT 600)
  endforeach()
endif()
if(HYDROGEN_TEST_CLANGXX AND HYDROGEN_TEST_CLANG_TIDY)
  foreach(c IN ITEMS nullptr:1 disabled:0)
    string(REPLACE ":" ";" pair "${c}")
    list(GET pair 0 name)
    list(GET pair 1 code)
    hydrogen_cli_test(build_tidy_${name} ${code} -DCLANGXX=${HYDROGEN_TEST_CLANGXX} -DTIDY=${HYDROGEN_TEST_CLANG_TIDY})
    set_tests_properties(cli_build_tidy_${name} PROPERTIES TIMEOUT 600)
  endforeach()
endif()
