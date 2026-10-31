cmake_minimum_required(VERSION 3.16)

# hal_demo — standalone ESP-IDF example demonstrating the portable HAL API.
#
# hq_platform is consumed as an external collection of ESP-IDF components (see
# README.md "Integrating into a downstream ESP-IDF application"). This example
# requests the portable HAL only and drives GPIO/PWM exclusively through the
# public HAL API (hal_types.h, hal_gpio.h, hal_pwm.h). No HAL source file is
# copied into this example: main/CMakeLists.txt declares `REQUIRES hq_hal` and
# the component's sources are compiled in place under src/hal.
#
# Component naming: ESP-IDF derives an external component's name from the
# basename of its component directory, so the HAL component is registered as
# `hq_hal` from src/hal/hq_hal — never from src/hal, which would override the
# framework `hal` component shipped with ESP-IDF. The registry in
# cmake/hq_components.cmake owns that mapping.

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
hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS hq_hal hq_osal hq_mongoose)
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(hal_demo)
