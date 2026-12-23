# hq_j1939: SAE J1939 on top of the CAN service (hq_can).
#
# Fieldbus layer: it depends on core (hq_osal) and on hq_can only; the HAL is
# reached through hq_can. Registered only when CONFIG_HQ_J1939 is enabled,
# which requires CONFIG_HQ_CAN.

set(HQ_J1939_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_j1939.c
)

set(HQ_J1939_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${HQ_CONFIG_DIR}
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_J1939_SOURCES}
    INCLUDE_DIRS ${HQ_J1939_PUBLIC_INCLUDES}
    REQUIRES hq_osal hq_can
  )
else()
  add_library(hq_j1939 STATIC ${HQ_J1939_SOURCES})
  target_include_directories(hq_j1939 PUBLIC ${HQ_J1939_PUBLIC_INCLUDES})
  target_link_libraries(hq_j1939 PUBLIC hq_osal hq_can)
endif()
