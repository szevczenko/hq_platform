cmake_minimum_required(VERSION 3.16)

get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
get_filename_component(ER_DEVICE_DIR "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

# Sets IDF_TARGET, which selects the target's pins below.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
include("${CMAKE_CURRENT_LIST_DIR}/../target_pins.cmake")
set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/escape_room_gateway_esp.defconfig")
er_apply_target_pins(HQ_DEFCONFIG)
set(HQ_COMPONENTS
  hq_osal hq_storage hq_hal hq_input hq_output
  hq_liveness hq_entity hq_entity_blocks
  hq_can hq_canopen hq_can_gateway
  hq_wifi hq_mongoose hq_net hq_mqtt
  hq_integration hq_nodered hq_entity_mqtt hq_cmd)

include("${HQ_REPO_ROOT}/cmake/hq_product_esp.cmake")
include("${HQ_REPO_ROOT}/cmake/codegen.cmake")

# main registers include paths below this directory at configure time.
file(MAKE_DIRECTORY "${HQ_CODEGEN_OUT_DIR}")
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})
# Only main and what it requires: keeps cmock, unity and other test-only
# ESP-IDF components out of the build.
set(COMPONENTS main)
project(escape_room_gateway)
