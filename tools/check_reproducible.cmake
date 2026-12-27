# Two clean builds of one source, in two different directories, must give
# the same bytes. Run it on its own, or through CTest's `reproducible` test:
#
#   cmake -DSOURCE=<checkout> -DWORK=<scratch dir> [-DGENERATOR=Ninja]
#         [-DCXX=<compiler>] [-DURL=<update document> -DREPO=owner/name] -P tools/check_reproducible.cmake
#
# Exits with an error naming every file whose SHA-256 differs.

if(NOT DEFINED SOURCE OR NOT DEFINED WORK)
  message(FATAL_ERROR "check_reproducible: SOURCE and WORK are required")
endif()
if(NOT DEFINED GENERATOR)
  set(GENERATOR "Ninja")
endif()

set(outputs hydrogen hydrogen_tests)
if(WIN32)
  list(TRANSFORM outputs APPEND ".exe")
endif()

foreach(side a b)
  # Different directory names, so a path that leaked into the binary would
  # show as a difference.
  set(dir "${WORK}/repro-${side}-${side}${side}")
  file(REMOVE_RECURSE "${dir}")
  set(args -S "${SOURCE}" -B "${dir}" -G "${GENERATOR}" -DCMAKE_BUILD_TYPE=Release)
  if(DEFINED CXX)
    list(APPEND args "-DCMAKE_CXX_COMPILER=${CXX}")
  endif()
  if(DEFINED REPO)
    list(APPEND args "-DHYDROGEN_UPDATE_URL=${URL}" "-DHYDROGEN_UPDATE_REPO=${REPO}")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" ${args} RESULT_VARIABLE r OUTPUT_QUIET ERROR_VARIABLE e)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "check_reproducible: configuring ${side} failed\n${e}")
  endif()
  execute_process(COMMAND "${CMAKE_COMMAND}" --build "${dir}" --target ${outputs}
                  RESULT_VARIABLE r OUTPUT_VARIABLE o ERROR_VARIABLE e)
  if(NOT r EQUAL 0)
    message(FATAL_ERROR "check_reproducible: building ${side} failed\n${o}${e}")
  endif()
  foreach(f ${outputs})
    file(SHA256 "${dir}/${f}" sum_${side}_${f})
  endforeach()
endforeach()

set(differ "")
foreach(f ${outputs})
  if(sum_a_${f} STREQUAL sum_b_${f})
    message(STATUS "${f}: ${sum_a_${f}} in both builds")
  else()
    string(APPEND differ "\n  ${f}: ${sum_a_${f}} and ${sum_b_${f}}")
  endif()
endforeach()
if(differ)
  message(FATAL_ERROR "check_reproducible: two builds differ:${differ}")
endif()
