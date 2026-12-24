# Early expansion is CMake script mode and cannot create build rules.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
  hq_codegen_require_python()
  hq_codegen_contract_header(
    "${HQ_DEVICE_CONTRACTS_DIR}/er_gateway.yaml"
    ER_CONTRACT_HEADER)

  set(ER_GATEWAY_TABLE "${HQ_CODEGEN_OUT_DIR}/hq_can_gateway_table.h")
  file(GLOB ER_GATEWAY_ENTITY_CONTRACTS CONFIGURE_DEPENDS
    "${HQ_ENTITY_CONTRACTS_DIR}/*.yaml")
  add_custom_command(
    OUTPUT "${ER_GATEWAY_TABLE}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${HQ_CODEGEN_OUT_DIR}"
    COMMAND "${HQ_PYTHON_EXECUTABLE}" "${HQ_CODEGEN_TOOL_DIR}/generate.py"
      "${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml"
      "${HQ_DEVICE_CONTRACTS_DIR}/er_rfid_node.yaml"
      --gateway-table "${ER_GATEWAY_TABLE}"
      --entities-dir "${HQ_ENTITY_CONTRACTS_DIR}"
      --canopen-extra-cob-id 0x500
      --canopen-extra-cob-id 0x300
      --canopen-extra-cob-id 0x680
      --canopen-extra-cob-id 0x780
    DEPENDS
      "${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml"
      "${HQ_DEVICE_CONTRACTS_DIR}/er_rfid_node.yaml"
      "${HQ_DEVICE_SCHEMA}" "${HQ_ENTITY_SCHEMA}"
      ${ER_GATEWAY_ENTITY_CONTRACTS} ${HQ_CODEGEN_SOURCES}
    COMMENT "Generating gateway decode tables"
    VERBATIM
  )
endif()

idf_component_register(
  SRCS
    main.c
    ${ER_DEVICE_DIR}/er_device.c
    ${ER_CONTRACT_HEADER}
    ${ER_GATEWAY_TABLE}
  INCLUDE_DIRS
    .
    ${ER_DEVICE_DIR}
    ${HQ_CODEGEN_OUT_DIR}
  REQUIRES
    esp_hw_support
    hq_osal hq_hal hq_input hq_output
    hq_liveness hq_entity hq_entity_blocks
    hq_can hq_canopen hq_can_gateway
    hq_wifi hq_mongoose hq_net hq_mqtt
    hq_integration hq_nodered hq_entity_mqtt hq_cmd
)
