set(HQ_CAN_GATEWAY_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/er_gateway.c
  ${CMAKE_CURRENT_SOURCE_DIR}/er_gateway_child.c
  ${CMAKE_CURRENT_SOURCE_DIR}/er_gateway_command.c
  ${CMAKE_CURRENT_SOURCE_DIR}/er_proto.c
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_can_gateway.c
)

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_CAN_GATEWAY_SOURCES}
    INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
    REQUIRES hq_can hq_canopen hq_entity hq_integration
    PRIV_REQUIRES hq_puzzle hq_osal json
  )
else()
  add_library(hq_can_gateway STATIC ${HQ_CAN_GATEWAY_SOURCES})
  target_compile_options(hq_can_gateway PRIVATE
    -Wall -Wextra -Werror -Wpedantic
  )
  target_include_directories(hq_can_gateway
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS} ${HQ_CONFIG_DIR}
  )
  target_link_libraries(hq_can_gateway
    PUBLIC hq_can hq_entity hq_integration
    PRIVATE hq_canopen hq_puzzle hq_osal hq_cjson
  )
endif()
