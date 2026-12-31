set(HQ_ENTITY_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity.c
)

set(HQ_ENTITY_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_ENTITY_SOURCES}
    INCLUDE_DIRS ${HQ_ENTITY_INCLUDE_DIRS}
  )
else()
  add_library(hq_entity STATIC ${HQ_ENTITY_SOURCES})
  target_include_directories(hq_entity
    PUBLIC ${HQ_ENTITY_INCLUDE_DIRS}
  )
endif()
