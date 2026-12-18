# examples/escape_room/CMakeLists.txt — escape-room reference (POSIX)
#
# Two applications over CAN: a puzzle node and the gateway that bridges the
# nodes to MQTT. Their logic is the static library `escape_room_lib`
# (er_proto / er_node / er_gateway); the tests link it too.
#
# Profiles: defconfig/escape_room_node.defconfig (node: no Wi-Fi, no MQTT, no
# integration) and defconfig/escape_room_gateway.defconfig (gateway).

if(CONFIG_HQ_CAN AND CONFIG_HQ_CANOPEN AND CONFIG_HQ_PUZZLE AND
   CONFIG_HQ_LIVENESS AND CONFIG_HQ_PLATFORM_POSIX)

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

  add_library(escape_room_lib STATIC
    ${ER_DIR}/er_proto.c
    ${ER_DIR}/er_node.c
    ${ER_DIR}/er_gateway.c
  )
  target_include_directories(escape_room_lib PUBLIC ${ER_DIR})
  target_compile_options(escape_room_lib PRIVATE -Wall -Wextra -Werror -Wpedantic)
  target_link_libraries(escape_room_lib PUBLIC escape_room_canopen hq_can hq_puzzle hq_liveness hq_osal)

  add_executable(escape_room_node ${ER_DIR}/escape_room_node.c)
  target_include_directories(escape_room_node PRIVATE ${ER_HAL_POSIX_DIR})
  target_compile_options(escape_room_node PRIVATE -Wall -Wextra -Werror -Wpedantic)
  target_link_libraries(escape_room_node escape_room_lib hq_hal pthread)
  set_target_properties(escape_room_node PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)

  if(CONFIG_HQ_MQTT)
    add_executable(escape_room_gateway ${ER_DIR}/escape_room_gateway.c)
    target_include_directories(escape_room_gateway PRIVATE ${ER_HAL_POSIX_DIR})
    target_compile_options(escape_room_gateway PRIVATE -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(escape_room_gateway escape_room_lib hq_mqtt hq_mongoose hq_hal pthread)
    set_target_properties(escape_room_gateway PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
  endif()

  # Host test: node, gateway and a recording MQTT stub on the virtual CAN bus.
  if(HQ_BUILD_TESTS)
    add_executable(escape_room_tests
      ${CMAKE_CURRENT_LIST_DIR}/../../tests/escape_room/escape_room_test.c)
    target_include_directories(escape_room_tests PRIVATE ${ER_HAL_POSIX_DIR})
    target_compile_options(escape_room_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(escape_room_tests escape_room_lib hq_hal unity pthread)
    set_target_properties(escape_room_tests PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/examples/bin)
    add_test(NAME escape_room_tests COMMAND escape_room_tests)
    set_tests_properties(escape_room_tests PROPERTIES
      LABELS "unit;escape_room" TIMEOUT 60)
  endif()

endif()
