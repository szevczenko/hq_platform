# hq_puzzle: escape-room puzzle domain logic.
#
# Pure logic: the C vtable (start/stop/solve/read/write), the puzzle state
# machine, the common traits (id, name, state, attempt counter, solved flag,
# persistent configuration), the compile-time puzzle list and the startup
# configuration loading through an injected store.  It has no I/O, no network
# and no fieldbus dependency; see
# c4_model/documentation/02-escape-room.md and include/hq_puzzle.h.

set(HQ_PUZZLE_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_puzzle.c
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_puzzle_config.c
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_puzzle_registry.c
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_puzzle_gpio_input.c
)

set(HQ_PUZZLE_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_PUZZLE_SOURCES}
    INCLUDE_DIRS ${HQ_PUZZLE_INCLUDES}
  )
else()
  add_library(hq_puzzle STATIC ${HQ_PUZZLE_SOURCES})
  target_include_directories(hq_puzzle
    PUBLIC ${HQ_PUZZLE_INCLUDES}
  )
endif()
