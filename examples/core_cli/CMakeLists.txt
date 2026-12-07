# examples/core_cli/CMakeLists.txt - POSIX host build of the core_cli example
#
# The example is added by examples/CMakeLists.txt and follows the Kconfig gate
# of the components it demonstrates: it is built only when the CLI and the
# storage service are enabled. The core_only profile
# (defconfig/posix_core_only.defconfig) is the reference configuration; the
# same source is built for ESP by examples/core_cli/esp.

if(CONFIG_HQ_CMD AND CONFIG_HQ_STORAGE)
  add_executable(core_cli
    ${CMAKE_CURRENT_LIST_DIR}/core_cli.c
  )

  target_include_directories(core_cli
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_compile_options(core_cli PRIVATE -Wall -Wextra -Werror -Wpedantic)

  target_link_libraries(core_cli
    hq_cmd
    hq_storage
    pthread
  )

  # A dedicated output directory: the target name matches the example
  # directory, so writing straight into ${CMAKE_BINARY_DIR}/examples would
  # collide with this subdirectory.
  set_target_properties(core_cli PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin
  )

  # Smoke test: drive the example non-interactively, prove that it runs the
  # built-in core commands and the example commands, and that 'exit' returns
  # cleanly. It runs under the unit label so `ctest -L unit` (and the
  # core_only profile check in scripts/check_profiles.sh) covers it.
  if(HQ_BUILD_TESTS)
    add_test(NAME core_cli_smoke_test
      COMMAND ${CMAKE_COMMAND}
              -DPROGRAM=$<TARGET_FILE:core_cli>
              -P ${CMAKE_CURRENT_LIST_DIR}/core_cli_smoke_test.cmake)
    set_tests_properties(core_cli_smoke_test PROPERTIES
      LABELS "unit;core_cli"
      TIMEOUT 60)
  endif()
endif() # CONFIG_HQ_CMD AND CONFIG_HQ_STORAGE
