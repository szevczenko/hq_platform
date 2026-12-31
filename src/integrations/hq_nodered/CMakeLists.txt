# hq_nodered — Node-RED bridge (integrations layer)
#
# Third implementation of the integration contract hq_integration.h: the hq/v1
# topic contract the Node-RED package (nodered/) speaks. The component is
# registered only when CONFIG_HQ_NODERED is enabled
# (cmake/hq_components.cmake), and that symbol follows the HQ_INTEGRATION
# choice, so an image contains exactly one implementation of the contract.
#
# nodered_integration.c is the only translation unit and holds the whole
# contract implementation on top of the MQTT client (hq_mqtt): the broker
# session, the availability last will, the retained meta/availability/state
# documents and, later, the command subscription. The public header is
# hq_integration.h; the component exports no header of its own.

set(NODERED_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/nodered_integration.c
)

if(ESP_PLATFORM)
  # The component uses the MQTT client, the OSAL and cJSON (json) inside its
  # implementation only, and hq_integration is the header-only contract it
  # implements. esp_hw_support provides esp_random() for the boot id.
  idf_component_register(SRCS ${NODERED_SOURCES}
                         PRIV_REQUIRES hq_osal hq_mqtt json hq_integration
                                       esp_hw_support)
else()
  add_library(hq_nodered STATIC ${NODERED_SOURCES})

  target_include_directories(hq_nodered
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../hq_integration/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../../connectivity/hq_mqtt/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/include
            ${HQ_CJSON_INCLUDE_DIRS}
            ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(hq_nodered
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/posix
    )
  elseif(CONFIG_HQ_PLATFORM_ESP)
    target_include_directories(hq_nodered
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/esp
    )
  endif()

  target_link_libraries(hq_nodered
    PUBLIC hq_integration
    PRIVATE hq_osal hq_mqtt hq_cjson
  )
endif()
