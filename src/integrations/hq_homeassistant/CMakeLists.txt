# hq_homeassistant — Home Assistant MQTT discovery (integrations layer)
#
# Second implementation of the integration contract hq_integration.h. The
# component is registered only when CONFIG_HQ_HOMEASSISTANT is enabled
# (cmake/hq_components.cmake), and that symbol follows the HQ_INTEGRATION
# choice, so an image contains either this implementation or the ThingsBoard
# one - never both, and never none of them by accident.
#
# ha_discovery.c is the pure-logic discovery builder (cJSON only); it needs no
# OSAL, no task and no configuration, which is what makes the wire format unit
# testable on the host in every profile.
#
# ha_integration.c implements the contract on top of the MQTT client
# (hq_mqtt): broker session, discovery publication, state topic, availability
# and command subscription.

set(HA_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

set(HA_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/ha_discovery.c
  ${CMAKE_CURRENT_SOURCE_DIR}/ha_integration.c
)

if(ESP_PLATFORM)
  # The public header exposes only standard types; hq_osal, hq_mqtt and json
  # (cJSON) are used solely by the implementation, and hq_integration is the
  # header-only contract the component implements.
  idf_component_register(SRCS ${HA_SOURCES}
                         INCLUDE_DIRS ${HA_PUBLIC_INCLUDES}
                         PRIV_REQUIRES hq_osal hq_mqtt json hq_integration)
else()
  add_library(hq_homeassistant STATIC ${HA_SOURCES})

  target_include_directories(hq_homeassistant
    PUBLIC ${HA_PUBLIC_INCLUDES}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../connectivity/hq_mqtt/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../hq_integration/include
            ${HQ_CJSON_INCLUDE_DIRS}
            ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(hq_homeassistant
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/posix
    )
  elseif(CONFIG_HQ_PLATFORM_ESP)
    target_include_directories(hq_homeassistant
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/esp
    )
  endif()

  target_link_libraries(hq_homeassistant
    PUBLIC hq_osal hq_mqtt hq_cjson hq_integration
  )
endif()
