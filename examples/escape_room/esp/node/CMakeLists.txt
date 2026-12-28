cmake_minimum_required(VERSION 3.16)

get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
get_filename_component(ER_DEVICE_DIR "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

# Sets IDF_TARGET, which selects the target's pins below.
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
include("${CMAKE_CURRENT_LIST_DIR}/../target_pins.cmake")
set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/escape_room_node_esp.defconfig")
er_apply_target_pins(HQ_DEFCONFIG)
set(HQ_COMPONENTS
  hq_osal hq_storage hq_hal hq_input hq_output
  hq_liveness hq_entity hq_entity_blocks
  hq_can hq_canopen hq_entity_canopen hq_cmd)

include("${HQ_REPO_ROOT}/cmake/hq_product_esp.cmake")
include("${HQ_REPO_ROOT}/cmake/codegen.cmake")

set(ER_CANOPEN_OD_DIR "${HQ_CODEGEN_OUT_DIR}/canopen_er_multi_io")
set(ER_CANOPEN_NODE_SOURCE "${HQ_REPO_ROOT}/third_party/CANopenNode/CANopen.c")
file(MAKE_DIRECTORY "${HQ_CODEGEN_OUT_DIR}" "${ER_CANOPEN_OD_DIR}")
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})
project(escape_room_node)
