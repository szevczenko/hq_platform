# examples/smart_home_button/CMakeLists.txt — POSIX host build
#
# The example is added by examples/CMakeLists.txt and follows the Kconfig gate
# of the components it demonstrates: it is built only when the complete
# smart-home (Wi-Fi) stack is enabled (input, application services, network,
# MQTT, ThingsBoard and Wi-Fi provisioning) and the network lifecycle gate is
# active. The reference configuration is defconfig/smart_home_wifi.defconfig
# (ESP) and defconfig/posix.defconfig (host, where the Wi-Fi link is simulated).
#
# The same source file is built for ESP-IDF by examples/smart_home_button/esp.

if(CONFIG_HQ_INPUT AND CONFIG_HQ_STORAGE AND CONFIG_HQ_APP_SERVICES AND
   CONFIG_HQ_MQTT AND CONFIG_HQ_THINGSBOARD AND CONFIG_HQ_MONGOOSE AND
   CONFIG_HQ_NET AND CONFIG_HQ_WIFI AND CONFIG_HQ_WIFI_PROVISIONING AND
   CONFIG_HQ_APP_GATE_NETWORK AND CONFIG_HQ_PLATFORM_POSIX)

  add_executable(smart_home_button
    ${CMAKE_CURRENT_LIST_DIR}/smart_home_button.c
  )

  target_include_directories(smart_home_button
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../src/integrations/hq_integration/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_compile_options(smart_home_button PRIVATE
    -Wall -Wextra -Werror -Wpedantic)

  target_link_libraries(smart_home_button
    hq_input
    hq_app_services
    hq_thingsboard
    hq_integration
    hq_mqtt
    hq_mongoose
    hq_net
    hq_wifi_provisioning
    hq_wifi
    hq_storage
    hq_osal
    pthread
  )

  set_target_properties(smart_home_button PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin
  )

  # Broker test: the example is driven non-interactively against a local MQTT
  # broker and the test subscribes to the ThingsBoard telemetry topic to prove
  # that the button state was published. The test reports SKIP (success) when
  # no broker is reachable, so `ctest -L unit` does not require infrastructure
  # that is not part of the profile. It runs under the unit label like every
  # other example smoke test.
  if(HQ_BUILD_TESTS)
    find_program(HQ_PYTHON3_EXECUTABLE python3)
    if(HQ_PYTHON3_EXECUTABLE)
      add_test(NAME smart_home_button_broker_test
        COMMAND ${HQ_PYTHON3_EXECUTABLE}
                ${CMAKE_CURRENT_LIST_DIR}/smart_home_button_broker_test.py
                $<TARGET_FILE:smart_home_button>)
      set_tests_properties(smart_home_button_broker_test PROPERTIES
        LABELS "unit;smart_home_button"
        TIMEOUT 120)
      message(STATUS "Examples: smart_home_button broker test registered")
    endif()
  endif()

endif() # smart-home (Wi-Fi) stack enabled
