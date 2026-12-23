set(HQ_ENTITY_BLOCKS_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity_blocks.c
)

set(HQ_ENTITY_BLOCKS_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_ENTITY_BLOCKS_SOURCES}
    INCLUDE_DIRS ${HQ_ENTITY_BLOCKS_INCLUDE_DIRS}
    REQUIRES hq_entity hq_input hq_output
  )
else()
  add_library(hq_entity_blocks STATIC ${HQ_ENTITY_BLOCKS_SOURCES})
  target_include_directories(hq_entity_blocks
    PUBLIC ${HQ_ENTITY_BLOCKS_INCLUDE_DIRS}
  )
  target_link_libraries(hq_entity_blocks
    PUBLIC hq_entity hq_input hq_output
  )
endif()
