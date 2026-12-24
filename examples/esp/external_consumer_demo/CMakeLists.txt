cmake_minimum_required(VERSION 3.16)

# Standalone ESP-IDF consumer of hq_platform. The repository root is not an
# ESP-IDF component; the hook returns only the enabled component directories.
# Set HQ_PRODUCT_DIR to add a product's Kconfig and registered components.
get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/esp.defconfig")

# Keep this minimal consumer limited to the components used by main.c. Naming
# them also makes a disabled requirement a configure-time error.
set(HQ_COMPONENTS
  hq_osal hq_mqtt hq_wifi hq_thingsboard
  hq_integration hq_mongoose hq_app_services)

include("${HQ_REPO_ROOT}/cmake/hq_product_esp.cmake")
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(external_consumer_demo)
