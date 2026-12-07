idf_component_register(
  SRCS ${CMAKE_CURRENT_LIST_DIR}/app_main.c
  INCLUDE_DIRS .
  REQUIRES hq_wifi_provisioning hq_osal hq_mongoose hq_wifi
)