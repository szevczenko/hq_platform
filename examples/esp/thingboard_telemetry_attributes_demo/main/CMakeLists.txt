idf_component_register(
  SRCS ${CMAKE_CURRENT_LIST_DIR}/../../../common/thingboard_telemetry_attributes_demo.c ${CMAKE_CURRENT_LIST_DIR}/app_main.c
  INCLUDE_DIRS .
  REQUIRES hq_thingsboard hq_osal json hq_wifi hq_mongoose hq_mqtt
)
