cmake_minimum_required(VERSION 3.16)
project(hq_app_services_tests LANGUAGES C)

set(PLATFORM_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
set(APP_SERVICES_DIR ${PLATFORM_ROOT}/src/core/hq_app_services)
set(OSAL_DIR ${PLATFORM_ROOT}/src/core/hq_osal)
set(CJSON_DIR ${PLATFORM_ROOT}/third_party/cJSON)
set(UNITY_DIR ${PLATFORM_ROOT}/tests/unity/src)
find_package(Threads REQUIRED)

# ---- Application state gate matrix ------------------------------------
#
# hq_app_state is a core component: its tests must build and run without any
# of the optional network components. The same test source is compiled once
# per gate configuration, so the compile-time gate selection (full network
# chain, no gates, heartbeat only) is exercised directly.
if(CONFIG_HQ_APP_SERVICES)
function(add_app_state_gate_test name)
  add_executable(${name}
    ${CMAKE_CURRENT_LIST_DIR}/app_state_gates_test.c
    ${CMAKE_CURRENT_LIST_DIR}/osal_test_support.c
    ${APP_SERVICES_DIR}/hq_app_state.c
    ${UNITY_DIR}/unity.c
  )
  set_target_properties(${name} PROPERTIES C_STANDARD 11)
  target_include_directories(${name} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/config
    ${APP_SERVICES_DIR}/include
    ${OSAL_DIR}/include
    ${OSAL_DIR}/posix
    ${UNITY_DIR}
  )
  target_compile_definitions(${name} PRIVATE
    CONFIG_HQ_PLATFORM_POSIX
    ${ARGN}
  )
  target_compile_options(${name} PRIVATE -Wall -Wextra -Werror -Wpedantic)
  target_link_libraries(${name} PRIVATE Threads::Threads)
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES LABELS "unit;platform;app_services")
endfunction()

add_app_state_gate_test(hq_app_state_full_tests
  CONFIG_HQ_APP_GATE_NETWORK=1
  CONFIG_HQ_APP_GATE_PROVISIONING=1
  CONFIG_HQ_APP_GATE_TLS=1
  CONFIG_HQ_APP_GATE_SYNC=1
)
add_app_state_gate_test(hq_app_state_no_network_tests)
add_app_state_gate_test(hq_app_state_heartbeat_tests
  CONFIG_HQ_APP_GATE_HEARTBEAT=1
)
endif() # CONFIG_HQ_APP_SERVICES

# ---- Application services suite ---------------------------------------
#
# hq_app_services is a core component: its suite builds and runs in every
# profile that enables the component, including the profiles without any
# broker integration. The ThingsBoard identity store is not part of this
# suite - it lives in the integration component and is covered by
# tests/thingsboard/tb_identity_tests.c. Its state-machine tests use the full
# network gate configuration.
if(CONFIG_HQ_APP_SERVICES)
add_executable(hq_app_services_tests
    app_services_test.c
    osal_file_mock.c
    osal_test_support.c
    ${APP_SERVICES_DIR}/hq_json_doc.c
    ${APP_SERVICES_DIR}/hq_device_info.c
    ${APP_SERVICES_DIR}/hq_app_state.c
    ${CJSON_DIR}/cJSON.c
    ${UNITY_DIR}/unity.c
)
set_target_properties(hq_app_services_tests PROPERTIES C_STANDARD 11)

target_include_directories(hq_app_services_tests PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/config
    ${APP_SERVICES_DIR}/include
    ${OSAL_DIR}/include
    ${OSAL_DIR}/posix
    ${CJSON_DIR}
    ${UNITY_DIR}
)

target_compile_definitions(hq_app_services_tests PRIVATE
    CONFIG_HQ_PLATFORM_POSIX
    CONFIG_HQ_APP_GATE_NETWORK=1
    CONFIG_HQ_APP_GATE_PROVISIONING=1
    CONFIG_HQ_APP_GATE_TLS=1
    CONFIG_HQ_APP_GATE_SYNC=1
)
target_compile_options(hq_app_services_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
set_source_files_properties(${CJSON_DIR}/cJSON.c ${UNITY_DIR}/unity.c
    PROPERTIES COMPILE_OPTIONS "-w")

target_link_libraries(hq_app_services_tests PRIVATE Threads::Threads)
enable_testing()
add_test(NAME hq_app_services_tests COMMAND hq_app_services_tests)
set_tests_properties(hq_app_services_tests PROPERTIES LABELS "unit;platform;app_services")
else()
  message(STATUS "Tests: hq_app_services_tests skipped (CONFIG_HQ_APP_SERVICES is disabled)")
endif()
