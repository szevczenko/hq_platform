# The ESP-IDF application component of the smart_home_button example. It
# compiles the shared example source from examples/smart_home_button; the
# Kconfig configuration (defconfig/smart_home_wifi.defconfig) selects the
# smart-home (Wi-Fi) profile.
idf_component_register(
  SRCS ${CMAKE_CURRENT_LIST_DIR}/../../smart_home_button.c
  INCLUDE_DIRS .
  REQUIRES hq_osal hq_hal hq_storage hq_app_services hq_input
           hq_wifi hq_mongoose hq_mqtt hq_net hq_wifi_provisioning
           hq_integration hq_thingsboard
)
