cmake_minimum_required(VERSION 3.16)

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
hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS hq_osal hq_mqtt hq_cmd hq_mongoose hq_wifi hq_thingsboard hq_integration hq_app_services)
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

# cert/ holds generated, gitignored test material. Always run the helper: it
# keeps a complete set and regenerates an incomplete one (for example after an
# interrupted generation), so the image never lacks part of the TLS identity.
execute_process(COMMAND bash ${HQ_REPO_ROOT}/scripts/generate_mqtt_test_certs.sh
                RESULT_VARIABLE HQ_CERT_RESULT)
if(NOT HQ_CERT_RESULT EQUAL 0)
  message(FATAL_ERROR "scripts/generate_mqtt_test_certs.sh failed (openssl required)")
endif()

if(COMMAND littlefs_create_partition_image)
  littlefs_create_partition_image(storage ${HQ_REPO_ROOT}/cert FLASH_IN_PROJECT)
else()
  message(STATUS "littlefs_create_partition_image not available; use prebuilt storage.littlefs")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(cmd_demo)
