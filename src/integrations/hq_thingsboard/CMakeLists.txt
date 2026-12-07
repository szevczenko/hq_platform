set(TB_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

set(TB_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_client.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_telemetry.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_attributes.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_rpc.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_state_sync.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_provision.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_enrollment.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_claim.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_firmware_update.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_ota_manager.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_identity.c
  ${CMAKE_CURRENT_SOURCE_DIR}/tb_integration.c
)

if(ESP_PLATFORM)
  # The ThingsBoard public headers expose only opaque handles and standard
  # types; hq_osal, hq_mqtt and json (cJSON) are used solely by the
  # implementation, so they are declared as private requirements.
  # tb_identity.h exposes hq_json_doc status codes (hq_app_services).
  # hq_integration is the integration-neutral contract implemented by
  # tb_integration.c: a header-only component, private to the implementation.
  idf_component_register(SRCS ${TB_SOURCES}
                         INCLUDE_DIRS ${TB_PUBLIC_INCLUDES}
                         REQUIRES hq_app_services
                         PRIV_REQUIRES hq_osal hq_mqtt json hq_integration)
else()
  add_library(hq_thingsboard STATIC ${TB_SOURCES})

  target_include_directories(hq_thingsboard
    PUBLIC ${TB_PUBLIC_INCLUDES}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../connectivity/hq_mqtt/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/include
            ${HQ_CJSON_INCLUDE_DIRS}
            ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(hq_thingsboard
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/posix
    )
  elseif(CONFIG_HQ_PLATFORM_ESP)
    target_include_directories(hq_thingsboard
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/esp
    )
  endif()

  target_link_libraries(hq_thingsboard
    PUBLIC hq_osal hq_mqtt hq_cjson hq_app_services
    PRIVATE hq_integration
  )
endif()
