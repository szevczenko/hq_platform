# Early expansion is CMake script mode and cannot create build rules.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
  hq_codegen_require_python()
  hq_codegen_contract_header(
    "${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml"
    ER_CONTRACT_HEADER)
  hq_codegen_canopen_od(
    "${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml"
    ER_OD_SOURCES 0x500 0x300 0x680 0x780)
endif()

idf_component_register(
  SRCS
    main.c
    ${ER_DEVICE_DIR}/er_device.c
    ${ER_CONTRACT_HEADER}
    ${ER_OD_SOURCES}
    ${ER_CANOPEN_NODE_SOURCE}
  INCLUDE_DIRS
    .
    ${ER_DEVICE_DIR}
    ${HQ_CODEGEN_OUT_DIR}
    ${ER_CANOPEN_OD_DIR}
  REQUIRES
    esp_hw_support nvs_flash
    hq_osal hq_hal hq_input hq_output
    hq_liveness hq_entity hq_entity_blocks
    hq_can hq_canopen hq_entity_canopen hq_cmd
  # The adapter, rather than main.c, references the generated OD and CANopen.c.
  WHOLE_ARCHIVE
)
