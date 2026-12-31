set(HQ_OUTPUT_SOURCES
  "hq_output.c"
)
set(HQ_OUTPUT_INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/include")

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_OUTPUT_SOURCES}
    INCLUDE_DIRS ${HQ_OUTPUT_INCLUDE_DIRS}
    PRIV_REQUIRES hq_hal
  )
else()
  add_library(hq_output STATIC ${HQ_OUTPUT_SOURCES})
  target_include_directories(hq_output PUBLIC ${HQ_OUTPUT_INCLUDE_DIRS})
  target_link_libraries(hq_output PRIVATE hq_hal)
endif()
