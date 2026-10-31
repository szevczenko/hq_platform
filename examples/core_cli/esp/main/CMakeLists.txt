# The ESP-IDF application component of the core_cli example. It compiles the
# shared example source from examples/core_cli/core_cli.c; the Kconfig
# configuration (esp_core_only.defconfig) selects the core_only profile.
idf_component_register(
  SRCS ${CMAKE_CURRENT_LIST_DIR}/../../core_cli.c
  INCLUDE_DIRS .
  REQUIRES hq_cmd hq_storage hq_osal
)
