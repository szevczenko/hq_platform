cmake_minimum_required(VERSION 3.16)

get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/esp.defconfig")
include(${HQ_REPO_ROOT}/cmake/configure.cmake)
include(${HQ_CONFIG_CMAKE})
include(${HQ_REPO_ROOT}/cmake/hq_components.cmake)
hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS osal mongoose)
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

set(SDKCONFIG_DEFAULTS "sdkconfig.default")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(osal_tests)
