# The fuzzer twice with one seed: each run must pass its own invariants, and
# the two must print the same digest of everything they saw.
#
#   cmake -DFUZZ=<hydrogen_fuzz> -DROUNDS=<n> [-DSEED=<n>] -P run_fuzz.cmake

if(NOT DEFINED SEED)
  set(SEED 20261207)
endif()

foreach(run 1 2)
  execute_process(COMMAND "${FUZZ}" ${SEED} ${ROUNDS}
                  RESULT_VARIABLE code OUTPUT_VARIABLE out_${run} ERROR_VARIABLE err)
  if(NOT code EQUAL 0)
    message(FATAL_ERROR "fuzz run ${run} failed (exit ${code})\n${out_${run}}${err}")
  endif()
  message(STATUS "run ${run}: ${out_${run}}")
endforeach()

if(NOT out_1 STREQUAL out_2)
  message(FATAL_ERROR "two fuzz runs with one seed differ:\n${out_1}${out_2}")
endif()
