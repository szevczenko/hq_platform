# The ESP-IDF application component of the smart_home_ha example. It compiles
# the shared example source from examples/smart_home_ha/smart_home_ha.c; the
# Kconfig configuration (defconfig/smart_home_ha_esp.defconfig) selects the
# Home Assistant integration.
idf_component_register(
  SRCS ${CMAKE_CURRENT_LIST_DIR}/../../smart_home_ha.c
  INCLUDE_DIRS . ${CMAKE_CURRENT_LIST_DIR}/../../../common
  REQUIRES hq_app_services hq_homeassistant hq_integration hq_mqtt
           hq_mongoose hq_net hq_wifi hq_wifi_provisioning hq_osal json
)
