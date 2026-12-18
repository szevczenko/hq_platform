# hq_can: CAN service on top of the CAN HAL (hal_can.h).
#
# Fieldbus layer: it depends on core (hq_osal) and hal (hq_hal) only. The
# component is registered only when CONFIG_HQ_CAN is enabled, which in turn
# requires CONFIG_HQ_HAL_CAN (a CAN backend for the platform).

set(HQ_CAN_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_can.c
)

set(HQ_CAN_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${HQ_CONFIG_DIR}
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_CAN_SOURCES}
    INCLUDE_DIRS ${HQ_CAN_PUBLIC_INCLUDES}
    REQUIRES hq_osal hq_hal
  )
else()
  add_library(hq_can STATIC ${HQ_CAN_SOURCES})
  target_include_directories(hq_can PUBLIC ${HQ_CAN_PUBLIC_INCLUDES})
  target_link_libraries(hq_can PUBLIC hq_osal hq_hal)
endif()
