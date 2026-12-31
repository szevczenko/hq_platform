# Early expansion is CMake script mode and cannot create build rules.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
  hq_codegen_require_python()
  hq_codegen_contract_header(
    "${HQ_DEVICE_CONTRACTS_DIR}/er_multi_io.yaml"
    ER_CONTRACT_HEADER)
endif()

idf_component_register(
  SRCS
    main.c
    ${ER_DEVICE_DIR}/er_device.c
    ${ER_CONTRACT_HEADER}
  INCLUDE_DIRS
    .
    ${ER_DEVICE_DIR}
    ${HQ_CODEGEN_OUT_DIR}
  REQUIRES
    esp_hw_support
    hq_osal hq_storage hq_hal hq_input hq_output
    hq_liveness hq_entity hq_entity_blocks
    hq_wifi hq_mongoose hq_net hq_mqtt
    hq_integration hq_nodered hq_entity_mqtt hq_cmd
)
