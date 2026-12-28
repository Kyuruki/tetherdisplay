# Runs PROGRAM with ARGS and checks both the exit code and that stderr holds TEXT. CTest alone ignores the
# exit code once PASS_REGULAR_EXPRESSION is set.
execute_process(COMMAND "${PROGRAM}" ${ARGS}
  RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 30)
if(NOT code STREQUAL "${CODE}")
  message(FATAL_ERROR "exit code ${code}, expected ${CODE}\n${out}${err}")
endif()
string(FIND "${err}" "${TEXT}" at)
if(at EQUAL -1)
  message(FATAL_ERROR "stderr does not contain '${TEXT}'\n${out}${err}")
endif()
