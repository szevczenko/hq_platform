# examples/smart_home_ha/CMakeLists.txt — POSIX host build
#
# The example is added by examples/CMakeLists.txt and follows the Kconfig gate
# of the components it demonstrates: it is built only when the smart-home stack
# and the Home Assistant integration are enabled and the network lifecycle gate
# is active. The reference configuration is defconfig/smart_home_ha.defconfig.
#
# The same source file is built for ESP-IDF by examples/smart_home_ha/esp.

if(CONFIG_HQ_APP_SERVICES AND CONFIG_HQ_MQTT AND CONFIG_HQ_HOMEASSISTANT AND
   CONFIG_HQ_MONGOOSE AND CONFIG_HQ_NET AND CONFIG_HQ_WIFI AND
   CONFIG_HQ_APP_GATE_NETWORK AND CONFIG_HQ_PLATFORM_POSIX)

  add_executable(smart_home_ha
    ${CMAKE_CURRENT_LIST_DIR}/smart_home_ha.c
  )

  target_include_directories(smart_home_ha
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../common
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/core/hq_app_services/include
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/core/hq_osal/include
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/core/hq_osal/posix
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/connectivity/hq_net/include
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/connectivity/hq_wifi
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/connectivity/hq_wifi_provisioning
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/integrations/hq_integration/include
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_compile_options(smart_home_ha PRIVATE
    -Wall -Wextra -Werror -Wpedantic)

  target_link_libraries(smart_home_ha
    hq_app_services
    hq_homeassistant
    hq_integration
    hq_mqtt
    hq_mongoose
    hq_net
    hq_wifi
    hq_osal
    hq_cjson
    pthread
  )

  set_target_properties(smart_home_ha PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin
  )

  # Smoke test: the example is started with a bounded run time and no broker.
  # It must come up (banner, state machine), fail to connect without crashing
  # and shut down cleanly: the Home Assistant integration has no broker-side
  # prerequisite of its own, so a missing broker is a normal offline start and
  # never a reason for a failed process. The discovery wire format is covered
  # by the hq_homeassistant unit tests, which need no broker either.
  if(HQ_BUILD_TESTS)
    find_program(HQ_PYTHON3_EXECUTABLE python3)
    if(HQ_PYTHON3_EXECUTABLE)
      add_test(NAME smart_home_ha_smoke_test
        COMMAND ${HQ_PYTHON3_EXECUTABLE}
                ${CMAKE_CURRENT_LIST_DIR}/smart_home_ha_smoke_test.py
                $<TARGET_FILE:smart_home_ha>)
      set_tests_properties(smart_home_ha_smoke_test PROPERTIES
        LABELS "unit;smart_home_ha"
        TIMEOUT 120)
      message(STATUS "Examples: smart_home_ha smoke test registered")
    endif()
  endif()

endif() # Home Assistant smart-home stack enabled
