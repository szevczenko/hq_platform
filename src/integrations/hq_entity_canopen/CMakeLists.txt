set(HQ_ENTITY_CANOPEN_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity_canopen.c
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_ENTITY_CANOPEN_SOURCES}
    INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/include
    REQUIRES hq_entity hq_can hq_canopen
    # esp_random() for the boot id.
    PRIV_REQUIRES esp_hw_support hq_osal
  )
else()
  add_library(hq_entity_canopen STATIC ${HQ_ENTITY_CANOPEN_SOURCES})
  target_compile_options(hq_entity_canopen PRIVATE
    -Wall -Wextra -Werror -Wpedantic
  )
  target_include_directories(hq_entity_canopen
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
  )
  target_link_libraries(hq_entity_canopen
    PUBLIC hq_entity hq_can hq_canopen
    PRIVATE hq_osal
  )
endif()
