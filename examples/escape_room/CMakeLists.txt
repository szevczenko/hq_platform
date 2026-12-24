# examples/escape_room/CMakeLists.txt — escape-room reference (POSIX)
#
# The legacy puzzle node remains in `escape_room_lib` with its hand-written OD;
# the gateway and protocol are provided by `hq_can_gateway`. Contract-driven
# multi-I/O nodes use `er_device` below with either the MQTT adapter or a
# separately linked generated CANopen OD.
#
# Profiles: defconfig/escape_room_node.defconfig (CAN node),
# defconfig/escape_room_gateway.defconfig (gateway), and
# defconfig/escape_room_node_mqtt.defconfig (direct MQTT node).

include(${HQ_REPO_ROOT}/cmake/codegen.cmake)

if(CONFIG_HQ_CAN AND CONFIG_HQ_CANOPEN AND CONFIG_HQ_CAN_GATEWAY AND
   CONFIG_HQ_PUZZLE AND CONFIG_HQ_LIVENESS AND CONFIG_HQ_PLATFORM_POSIX)

  set(ER_DIR ${CMAKE_CURRENT_LIST_DIR})
  set(ER_HAL_POSIX_DIR ${CMAKE_CURRENT_LIST_DIR}/../../src/hal/hq_hal/posix)

  # CANopenNode's CANopen.c needs the node's object dictionary (OD.h), so it
  # is built here with canopen/OD.c, not inside hq_canopen. Third-party style,
  # so without -Werror.
  add_library(escape_room_canopen STATIC
    ${HQ_CANOPEN_NODE_SOURCE}
    ${ER_DIR}/canopen/OD.c
  )
  target_include_directories(escape_room_canopen PUBLIC ${ER_DIR}/canopen)
  target_link_libraries(escape_room_canopen PUBLIC hq_canopen)

  add_library(escape_room_lib STATIC ${ER_DIR}/er_node.c)
  target_include_directories(escape_room_lib PUBLIC ${ER_DIR})
  target_compile_options(escape_room_lib PRIVATE -Wall -Wextra -Werror -Wpedantic)
  target_link_libraries(escape_room_lib PUBLIC escape_room_canopen hq_can_gateway hq_can hq_puzzle hq_liveness hq_osal)

  hq_codegen_require_python()
  hq_codegen_contract_header(
    ${HQ_DEVICE_CONTRACTS_DIR}/er_gateway.yaml
    ER_GATEWAY_CONTRACT_HEADER
  )
  set(ER_GATEWAY_TABLE ${HQ_CODEGEN_OUT_DIR}/hq_can_gateway_table.h)
  file(GLOB ER_GATEWAY_ENTITY_CONTRACTS CONFIGURE_DEPENDS
    ${HQ_ENTITY_CONTRACTS_DIR}/*.yaml)
  add_custom_command(
    OUTPUT ${ER_GATEWAY_TABLE}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${HQ_CODEGEN_OUT_DIR}
    COMMAND ${HQ_PYTHON_EXECUTABLE} ${HQ_CODEGEN_TOOL_DIR}/generate.py
      ${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml
      ${HQ_DEVICE_CONTRACTS_DIR}/er_rfid_node.yaml
      --gateway-table ${ER_GATEWAY_TABLE}
      --entities-dir ${HQ_ENTITY_CONTRACTS_DIR}
      --canopen-extra-cob-id 0x500
      --canopen-extra-cob-id 0x300
      --canopen-extra-cob-id 0x680
      --canopen-extra-cob-id 0x780
    DEPENDS
      ${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml
      ${HQ_DEVICE_CONTRACTS_DIR}/er_rfid_node.yaml
      ${HQ_DEVICE_SCHEMA} ${HQ_ENTITY_SCHEMA}
      ${ER_GATEWAY_ENTITY_CONTRACTS} ${HQ_CODEGEN_SOURCES}
    COMMENT "Generating gateway decode tables"
    VERBATIM
  )

  if(CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE AND CONFIG_HQ_ENTITY_MQTT AND
     CONFIG_HQ_ENTITY_BLOCKS AND NOT CONFIG_HQ_INTEGRATION_NONE)
    add_executable(escape_room_gateway
      ${ER_DIR}/escape_room_gateway.c
      ${ER_GATEWAY_CONTRACT_HEADER} ${ER_GATEWAY_TABLE})
    target_include_directories(escape_room_gateway PRIVATE
      ${ER_HAL_POSIX_DIR} ${HQ_CODEGEN_OUT_DIR})
    target_compile_options(escape_room_gateway PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(escape_room_gateway
      escape_room_device_lib escape_room_rfid_fake_posix hq_entity_mqtt
      hq_can_gateway hq_can hq_hal hq_osal hq_mongoose pthread)
    if(CONFIG_HQ_INTEGRATION_THINGSBOARD)
      target_link_libraries(escape_room_gateway hq_thingsboard)
    elseif(CONFIG_HQ_INTEGRATION_NODERED)
      target_link_libraries(escape_room_gateway hq_nodered)
    elseif(CONFIG_HQ_INTEGRATION_HOMEASSISTANT)
      target_link_libraries(escape_room_gateway hq_homeassistant)
    endif()
    set_target_properties(escape_room_gateway PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
  endif()

  # Host test: node, gateway and a recording MQTT stub on the virtual CAN bus.
  if(HQ_BUILD_TESTS)
    add_executable(escape_room_tests
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/escape_room/escape_room_test.c
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/hq_entity_mqtt/integration_stub.c)
    target_include_directories(escape_room_tests PRIVATE
      ${ER_HAL_POSIX_DIR}
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/hq_entity_mqtt)
    target_compile_options(escape_room_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(escape_room_tests escape_room_lib hq_hal unity pthread)
    set_target_properties(escape_room_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
    add_test(NAME escape_room_tests COMMAND escape_room_tests)
    set_tests_properties(escape_room_tests PROPERTIES
      LABELS "unit;escape_room" TIMEOUT 60)

    if(NOT CONFIG_HQ_INTEGRATION_NONE)
      add_executable(er_gateway_child_tests
        ${CMAKE_CURRENT_LIST_DIR}/../../tests/escape_room/er_gateway_child_test.c
        ${CMAKE_CURRENT_LIST_DIR}/../../tests/hq_entity_mqtt/integration_stub.c)
      target_include_directories(er_gateway_child_tests PRIVATE
        ${ER_HAL_POSIX_DIR}
        ${HQ_CODEGEN_OUT_DIR}
        ${CMAKE_CURRENT_LIST_DIR}/../../tests/hq_entity_mqtt)
      target_compile_options(er_gateway_child_tests PRIVATE
        -Wall -Wextra -Werror -Wpedantic)
      target_link_libraries(er_gateway_child_tests
        escape_room_lib hq_cjson hq_hal unity pthread)
      set_target_properties(er_gateway_child_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
      add_test(NAME er_gateway_child_tests COMMAND er_gateway_child_tests)
      set_tests_properties(er_gateway_child_tests PROPERTIES
        LABELS "unit;escape_room;canopen;gateway" TIMEOUT 60)
    endif()

    if(NOT CONFIG_HQ_INTEGRATION_NONE)
      target_sources(er_gateway_child_tests PRIVATE
        ${ER_GATEWAY_TABLE} ${ER_GATEWAY_CONTRACT_HEADER})
    endif()
    add_executable(er_gateway_decode_tests
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/escape_room/er_gateway_decode_test.c
      ${ER_GATEWAY_TABLE})
    target_include_directories(er_gateway_decode_tests PRIVATE ${HQ_CODEGEN_OUT_DIR})
    target_compile_options(er_gateway_decode_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(er_gateway_decode_tests hq_can_gateway unity pthread)
    set_target_properties(er_gateway_decode_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
    add_test(NAME er_gateway_decode_tests COMMAND er_gateway_decode_tests)
    set_tests_properties(er_gateway_decode_tests PROPERTIES
      LABELS "unit;escape_room;canopen;gateway" TIMEOUT 60)
  endif()

endif()

# Contract-driven multi-I/O nodes share the same HAL block setup and liveness.
# The transport is selected at runtime so the full POSIX profile can build both.
if(CONFIG_HQ_PLATFORM_POSIX AND CONFIG_HQ_LIVENESS AND CONFIG_HQ_ENTITY AND
   CONFIG_HQ_ENTITY_BLOCKS AND
   (CONFIG_HQ_ENTITY_MQTT OR CONFIG_HQ_ENTITY_CANOPEN))
  set(ER_DEVICE_DIR ${CMAKE_CURRENT_LIST_DIR})
  set(ER_DEVICE_HAL_POSIX_DIR ${CMAKE_CURRENT_LIST_DIR}/../../src/hal/hq_hal/posix)
  hq_codegen_require_python()
  hq_codegen_contract_header(
    ${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml
    ER_MULTI_IO_CONTRACT_HEADER
  )

  if(CONFIG_HQ_ENTITY_CANOPEN)
    hq_codegen_canopen_od(
      ${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml
      ER_MULTI_IO_OD_SOURCES 0x500 0x300 0x680 0x780)
    list(GET ER_MULTI_IO_OD_SOURCES 2 ER_MULTI_IO_INDEX_HEADER)
    add_library(escape_room_multi_io_canopen STATIC
      ${HQ_CANOPEN_NODE_SOURCE}
      ${ER_MULTI_IO_OD_SOURCES})
    target_include_directories(escape_room_multi_io_canopen PUBLIC
      ${HQ_CODEGEN_OUT_DIR}/canopen_er_multi_io)
    target_link_libraries(escape_room_multi_io_canopen PUBLIC hq_canopen)
  endif()

  add_library(escape_room_device_lib STATIC ${ER_DEVICE_DIR}/er_device.c)
  target_include_directories(escape_room_device_lib PUBLIC ${ER_DEVICE_DIR})
  target_compile_options(escape_room_device_lib PRIVATE
    -Wall -Wextra -Werror -Wpedantic)
  target_link_libraries(escape_room_device_lib
    PUBLIC hq_entity hq_entity_blocks hq_liveness hq_hal hq_osal)

  add_library(escape_room_rfid_fake_posix STATIC
    ${ER_DEVICE_DIR}/er_rfid_fake_posix.c)
  target_include_directories(escape_room_rfid_fake_posix PUBLIC ${ER_DEVICE_DIR})
  target_compile_options(escape_room_rfid_fake_posix PRIVATE
    -Wall -Wextra -Werror -Wpedantic)
  target_link_libraries(escape_room_rfid_fake_posix PUBLIC hq_entity_blocks)

  if(CONFIG_HQ_ENTITY_CANOPEN)
    add_executable(escape_room_node
      ${ER_DEVICE_DIR}/escape_room_node.c
      ${ER_MULTI_IO_CONTRACT_HEADER}
      ${ER_MULTI_IO_INDEX_HEADER})
    target_include_directories(escape_room_node PRIVATE
      ${HQ_CODEGEN_OUT_DIR}
      ${HQ_CODEGEN_OUT_DIR}/canopen_er_multi_io
      ${ER_DEVICE_HAL_POSIX_DIR})
    target_compile_options(escape_room_node PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(escape_room_node
      escape_room_device_lib hq_entity_canopen escape_room_multi_io_canopen
      hq_can hq_hal hq_osal pthread)
    set_target_properties(escape_room_node PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
    if(HQ_BUILD_TESTS)
      # CANopenNode has one process-wide OD, so the second POSIX node gets its
      # own generated identity and COB-ID set rather than a runtime ID override.
      set(ER_NODE2_OD_DIR ${HQ_CODEGEN_OUT_DIR}/canopen_er_multi_io_node2)
      set(ER_NODE2_OD_SOURCES
        ${ER_NODE2_OD_DIR}/OD.c
        ${ER_NODE2_OD_DIR}/OD.h
        ${ER_NODE2_OD_DIR}/hq_contract_er_multi_io_canopen.h)
      file(GLOB ER_NODE2_ENTITY_CONTRACTS CONFIGURE_DEPENDS
        ${HQ_ENTITY_CONTRACTS_DIR}/*.yaml)
      add_custom_command(
        OUTPUT ${ER_NODE2_OD_SOURCES}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${ER_NODE2_OD_DIR}
        COMMAND ${HQ_PYTHON_EXECUTABLE} ${HQ_CODEGEN_TOOL_DIR}/generate.py
          ${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml
          --canopen-od ${ER_NODE2_OD_DIR}
          --canopen-node-id 2
          --entities-dir ${HQ_ENTITY_CONTRACTS_DIR}
          --canopen-extra-cob-id 0x500
          --canopen-extra-cob-id 0x300
          --canopen-extra-cob-id 0x680
          --canopen-extra-cob-id 0x780
        DEPENDS
          ${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml
          ${HQ_DEVICE_SCHEMA} ${HQ_ENTITY_SCHEMA}
          ${ER_NODE2_ENTITY_CONTRACTS} ${HQ_CODEGEN_SOURCES}
        COMMENT "Generating node 2 CANopen object dictionary"
        VERBATIM
      )
      list(GET ER_NODE2_OD_SOURCES 2 ER_NODE2_INDEX_HEADER)
      add_library(escape_room_multi_io_canopen_node2 STATIC
        ${HQ_CANOPEN_NODE_SOURCE} ${ER_NODE2_OD_SOURCES})
      target_include_directories(escape_room_multi_io_canopen_node2 PUBLIC
        ${ER_NODE2_OD_DIR})
      target_link_libraries(escape_room_multi_io_canopen_node2 PUBLIC hq_canopen)
      add_executable(escape_room_node_2
        ${ER_DEVICE_DIR}/escape_room_node.c
        ${ER_MULTI_IO_CONTRACT_HEADER} ${ER_NODE2_INDEX_HEADER})
      target_include_directories(escape_room_node_2 PRIVATE
        ${ER_NODE2_OD_DIR} ${HQ_CODEGEN_OUT_DIR} ${ER_DEVICE_HAL_POSIX_DIR})
      target_compile_options(escape_room_node_2 PRIVATE
        -Wall -Wextra -Werror -Wpedantic)
      target_link_libraries(escape_room_node_2
        escape_room_device_lib hq_entity_canopen escape_room_multi_io_canopen_node2
        hq_can hq_hal hq_osal pthread)
      set_target_properties(escape_room_node_2 PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
    endif()
  endif()

  if(CONFIG_HQ_ENTITY_MQTT AND CONFIG_HQ_INTEGRATION_NODERED AND
     CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE)
    add_executable(escape_room_mqtt_node
      ${ER_DEVICE_DIR}/escape_room_mqtt_node.c
      ${ER_MULTI_IO_CONTRACT_HEADER})
    target_include_directories(escape_room_mqtt_node PRIVATE ${HQ_CODEGEN_OUT_DIR})
    target_compile_options(escape_room_mqtt_node PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(escape_room_mqtt_node
      escape_room_device_lib hq_entity_mqtt hq_nodered hq_mongoose hq_osal pthread)
    set_target_properties(escape_room_mqtt_node PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
  endif()

  if(HQ_BUILD_TESTS)
    add_executable(er_rfid_fake_posix_tests
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/escape_room/er_rfid_fake_posix_test.c)
    target_compile_options(er_rfid_fake_posix_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(er_rfid_fake_posix_tests
      escape_room_rfid_fake_posix unity)
    add_test(NAME er_rfid_fake_posix_tests COMMAND er_rfid_fake_posix_tests)
    set_tests_properties(er_rfid_fake_posix_tests PROPERTIES
      LABELS "unit;escape_room" TIMEOUT 60)
  endif()

  if(HQ_BUILD_TESTS AND CONFIG_HQ_ENTITY_MQTT)
    add_executable(er_device_tests
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/escape_room/er_device_test.c
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/hq_entity_mqtt/integration_stub.c
      ${ER_MULTI_IO_CONTRACT_HEADER})
    target_include_directories(er_device_tests PRIVATE
      ${HQ_CODEGEN_OUT_DIR}
      ${ER_DEVICE_HAL_POSIX_DIR}
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/hq_entity_mqtt)
    target_compile_options(er_device_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(er_device_tests
      escape_room_device_lib hq_entity_mqtt hq_cjson hq_hal unity pthread)
    set_target_properties(er_device_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
    add_test(NAME er_device_tests COMMAND er_device_tests)
    set_tests_properties(er_device_tests PROPERTIES
      LABELS "unit;escape_room" TIMEOUT 60)

    if(NOT DEFINED ER_GATEWAY_CONTRACT_HEADER)
      hq_codegen_contract_header(
        ${HQ_DEVICE_CONTRACTS_DIR}/er_gateway.yaml
        ER_GATEWAY_CONTRACT_HEADER)
    endif()
    add_executable(er_gateway_device_tests
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/escape_room/er_gateway_device_test.c
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/hq_entity_mqtt/integration_stub.c
      ${ER_GATEWAY_CONTRACT_HEADER})
    target_include_directories(er_gateway_device_tests PRIVATE
      ${HQ_CODEGEN_OUT_DIR} ${ER_DEVICE_HAL_POSIX_DIR}
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/hq_entity_mqtt)
    target_compile_options(er_gateway_device_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(er_gateway_device_tests
      escape_room_device_lib escape_room_rfid_fake_posix hq_entity_mqtt
      hq_cjson hq_hal unity pthread)
    add_test(NAME er_gateway_device_tests COMMAND er_gateway_device_tests)
    set_tests_properties(er_gateway_device_tests PROPERTIES
      LABELS "unit;escape_room" TIMEOUT 60)
  endif()

  if(HQ_BUILD_TESTS AND CONFIG_HQ_ENTITY_CANOPEN)
    add_executable(er_canopen_node_tests
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/escape_room/er_canopen_node_test.c
      ${ER_MULTI_IO_CONTRACT_HEADER}
      ${ER_MULTI_IO_INDEX_HEADER})
    target_include_directories(er_canopen_node_tests PRIVATE
      ${HQ_CODEGEN_OUT_DIR}
      ${HQ_CODEGEN_OUT_DIR}/canopen_er_multi_io
      ${ER_DEVICE_HAL_POSIX_DIR})
    target_compile_options(er_canopen_node_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(er_canopen_node_tests
      escape_room_device_lib hq_entity_canopen escape_room_multi_io_canopen
      hq_can hq_hal hq_osal unity pthread)
    set_target_properties(er_canopen_node_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
    add_test(NAME er_canopen_node_tests COMMAND er_canopen_node_tests)
    set_tests_properties(er_canopen_node_tests PROPERTIES
      LABELS "unit;escape_room;canopen" TIMEOUT 60)
  endif()
endif()
