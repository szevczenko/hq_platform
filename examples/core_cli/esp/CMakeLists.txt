cmake_minimum_required(VERSION 3.16)

# examples/core_cli/esp - ESP-IDF project for the core_cli example.
#
# The example uses the core_only profile (osal, storage and hq_cmd; no
# network), so the defconfig below is the single source of the configuration.
# The same application source is built by the POSIX host target in
# examples/core_cli/CMakeLists.txt.

get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/esp_core_only.defconfig")

# Generate and load the Kconfig configuration (CONFIG_* variables) before
# anything configuration dependent: platform selection, the component registry
# and the littlefs backend all read it.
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
hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS hq_osal hq_storage hq_cmd)
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(core_cli)
