# hq_canopen: CANopenNode on top of the CAN service (hq_can).
#
# Fieldbus layer: core (hq_osal) and hq_can only. The component compiles the
# stack core and the hq_can driver. CANopen.c depends on the product's object
# dictionary (OD.h counters), so it is NOT part of the library: a product adds
# HQ_CANOPEN_NODE_SOURCE and its own OD.c to its target and uses
# HQ_CANOPEN_STACK_DIR as an include directory.

set(HQ_CANOPEN_STACK_DIR ${CMAKE_CURRENT_LIST_DIR}/../../../third_party/CANopenNode)
get_filename_component(HQ_CANOPEN_STACK_DIR "${HQ_CANOPEN_STACK_DIR}" ABSOLUTE)

if(NOT EXISTS "${HQ_CANOPEN_STACK_DIR}/CANopen.c")
  message(FATAL_ERROR
    "CONFIG_HQ_CANOPEN needs third_party/CANopenNode "
    "(git submodule update --init third_party/CANopenNode)")
endif()

set(HQ_CANOPEN_NODE_SOURCE ${HQ_CANOPEN_STACK_DIR}/CANopen.c
    CACHE INTERNAL "CANopenNode CANopen.c, compiled with the product OD")
set(HQ_CANOPEN_STACK_INCLUDE_DIR ${HQ_CANOPEN_STACK_DIR}
    CACHE INTERNAL "CANopenNode include root")

set(HQ_CANOPEN_SOURCES
  ${CMAKE_CURRENT_LIST_DIR}/hq_canopen_driver.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_Emergency.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_fifo.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_HBconsumer.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_NMT_Heartbeat.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_Node_Guarding.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_ODinterface.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_PDO.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_SDOserver.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_SYNC.c
  ${HQ_CANOPEN_STACK_DIR}/301/CO_TIME.c
  ${HQ_CANOPEN_STACK_DIR}/301/crc16-ccitt.c
)

if(CONFIG_HQ_CANOPEN_SDO_CLIENT)
  list(APPEND HQ_CANOPEN_SOURCES ${HQ_CANOPEN_STACK_DIR}/301/CO_SDOclient.c)
endif()

set(HQ_CANOPEN_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_LIST_DIR}/include
  ${HQ_CANOPEN_STACK_DIR}
  ${HQ_CONFIG_DIR}
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_CANOPEN_SOURCES}
    INCLUDE_DIRS ${HQ_CANOPEN_PUBLIC_INCLUDES}
    REQUIRES hq_osal hq_can hq_hal
  )
else()
  add_library(hq_canopen STATIC ${HQ_CANOPEN_SOURCES})
  target_include_directories(hq_canopen PUBLIC ${HQ_CANOPEN_PUBLIC_INCLUDES})
  target_link_libraries(hq_canopen PUBLIC hq_osal hq_can hq_hal)
endif()
