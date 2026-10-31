# examples/core_cli/core_cli_smoke_test.cmake
#
# Non-interactive smoke test for the core_cli example. It feeds a small
# command script through stdin (the example only switches the terminal to raw
# mode when stdin is a TTY) and checks the observable output of the built-in
# core commands and of the example commands.

if(NOT DEFINED PROGRAM)
  message(FATAL_ERROR "core_cli smoke test: PROGRAM is not set")
endif()

set(input_file "${CMAKE_CURRENT_BINARY_DIR}/core_cli_smoke_input.txt")
file(WRITE "${input_file}" "help\nhello\nstatus\necho hello core\nexit\n")

execute_process(
  COMMAND "${PROGRAM}"
  INPUT_FILE "${input_file}"
  OUTPUT_VARIABLE output
  ERROR_VARIABLE error_output
  RESULT_VARIABLE result
  TIMEOUT 30
)

if(NOT result EQUAL 0)
  message(FATAL_ERROR
    "core_cli smoke test: program exited with ${result}\n"
    "stdout:\n${output}\nstderr:\n${error_output}")
endif()

# Built-in core command (hello) and the example commands (status, echo, exit).
set(expected
  "Hello World!"
  "osal + storage + hq_cmd, network disabled"
  "storage: mounted"
  "echo: hello core"
  "core_cli: shutting down"
  "core_cli stopped."
)

foreach(token IN LISTS expected)
  string(FIND "${output}" "${token}" position)
  if(position EQUAL -1)
    message(FATAL_ERROR
      "core_cli smoke test: expected '${token}' in the output\n"
      "stdout:\n${output}\nstderr:\n${error_output}")
  endif()
endforeach()
