cmake_minimum_required(VERSION 3.16)

# examples/smart_home_button/esp — ESP-IDF project for the smart_home_button
# example.
#
# The example uses the smart_home_wifi profile (Wi-Fi, provisioning, MQTT,
# ThingsBoard, input and the network lifecycle gates), so the defconfig below
# is the single source of the hq_platform configuration. The same application
# source is built by the POSIX host target in
# examples/smart_home_button/CMakeLists.txt.

get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/smart_home_wifi.defconfig")

# Generate and load the Kconfig configuration (CONFIG_* variables) before
# anything configuration dependent: platform selection, the component registry
# and the mongoose packed filesystem all read it.
include(${HQ_REPO_ROOT}/cmake/configure.cmake)
include(${HQ_CONFIG_CMAKE})
include(${HQ_REPO_ROOT}/cmake/esp.cmake)
include(${HQ_REPO_ROOT}/cmake/modules.cmake)

# ESP-IDF component list. The directories are NOT listed here: they come from
# the single component registry (cmake/hq_components.cmake), which also gates
# every component on its Kconfig symbol. A component disabled in the
# configuration is therefore never offered to ESP-IDF, so none of its sources
# is compiled. The components named below are additionally requested by this
# example; a configuration that disables one of them fails at configure time.
include(${HQ_REPO_ROOT}/cmake/hq_components.cmake)
hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS
  hq_osal hq_hal hq_storage hq_app_services hq_input
  hq_wifi hq_mongoose hq_mqtt hq_net hq_wifi_provisioning
  hq_integration hq_thingsboard)
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(smart_home_button)
