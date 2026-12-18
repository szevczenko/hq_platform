# hq_liveness: pure domain logic (heartbeat watchdog, manual mode, timeout
# policy). It has no I/O and no component dependency: the clock and the
# persistent manual-mode flag are injected by the caller through the interfaces
# declared in include/hq_liveness.h.

set(HQ_LIVENESS_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_liveness.c
)

set(HQ_LIVENESS_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_LIVENESS_SOURCES}
    INCLUDE_DIRS ${HQ_LIVENESS_INCLUDES}
  )
else()
  add_library(hq_liveness STATIC ${HQ_LIVENESS_SOURCES})
  target_include_directories(hq_liveness
    PUBLIC ${HQ_LIVENESS_INCLUDES}
  )
endif()
