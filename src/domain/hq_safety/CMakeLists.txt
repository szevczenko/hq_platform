# hq_safety: pure domain logic (heartbeat watchdog, manual mode, timeout
# policy). It has no I/O and no component dependency: the clock and the
# persistent manual-mode flag are injected by the caller through the interfaces
# declared in include/hq_safety.h.

set(HQ_SAFETY_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_safety.c
)

set(HQ_SAFETY_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_SAFETY_SOURCES}
    INCLUDE_DIRS ${HQ_SAFETY_INCLUDES}
  )
else()
  add_library(hq_safety STATIC ${HQ_SAFETY_SOURCES})
  target_include_directories(hq_safety
    PUBLIC ${HQ_SAFETY_INCLUDES}
  )
endif()
