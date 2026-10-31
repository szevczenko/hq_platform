cmake_minimum_required(VERSION 3.16)

# external_consumer_demo — standalone ESP-IDF consumer of hq_platform.
#
# hq_platform is consumed as an external collection of ESP-IDF components (see
# README.md "Integrating into a downstream ESP-IDF application"). The repository
# root must NOT be listed in EXTRA_COMPONENT_DIRS — only the component
# directories are registered, and they come from the shared registry in
# cmake/hq_components.cmake (including the ones pulled in transitively: hq_osal via
# hq_wifi/hq_thingsboard, hq_mongoose via hq_mqtt/hq_thingsboard, hq_integration via
# hq_thingsboard). No hq_platform source file is copied into this example.

get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/esp.defconfig")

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
hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS hq_osal hq_mqtt hq_wifi hq_thingsboard hq_integration hq_mongoose hq_app_services)
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(external_consumer_demo)
