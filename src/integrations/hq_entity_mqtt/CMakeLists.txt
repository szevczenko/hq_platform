set(HQ_ENTITY_MQTT_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity_mqtt.c
)

set(HQ_ENTITY_MQTT_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_ENTITY_MQTT_SOURCES}
    INCLUDE_DIRS ${HQ_ENTITY_MQTT_INCLUDE_DIRS}
    PRIV_INCLUDE_DIRS ${HQ_CONFIG_DIR}
    REQUIRES hq_entity hq_integration
    PRIV_REQUIRES json
  )
else()
  add_library(hq_entity_mqtt STATIC ${HQ_ENTITY_MQTT_SOURCES})
  target_include_directories(hq_entity_mqtt
    PUBLIC ${HQ_ENTITY_MQTT_INCLUDE_DIRS}
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
            ${HQ_CONFIG_DIR}
  )
  target_link_libraries(hq_entity_mqtt
    PUBLIC hq_entity hq_integration
    PRIVATE hq_cjson
  )
endif()
