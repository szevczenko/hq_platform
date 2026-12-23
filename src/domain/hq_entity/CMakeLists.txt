set(HQ_ENTITY_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(ESP_PLATFORM)
  idf_component_register(INCLUDE_DIRS ${HQ_ENTITY_INCLUDE_DIRS})
else()
  add_library(hq_entity INTERFACE)
  target_include_directories(hq_entity INTERFACE
    ${HQ_ENTITY_INCLUDE_DIRS}
  )
endif()
