# hq_nodered — Node-RED bridge (integrations layer)
#
# Third implementation of the integration contract hq_integration.h: the hq/v1
# topic contract the Node-RED package (nodered/) speaks. The component is
# registered only when CONFIG_HQ_NODERED is enabled
# (cmake/hq_components.cmake), and that symbol follows the HQ_INTEGRATION
# choice, so an image contains exactly one implementation of the contract.
#
# nodered_integration.c is the only translation unit and holds the whole
# contract implementation. The public header is hq_integration.h; the component
# exports no header of its own.

set(NODERED_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/nodered_integration.c
)

if(ESP_PLATFORM)
  # hq_integration is the header-only contract the component implements. The
  # MQTT client is required by the Kconfig symbol and becomes a build
  # dependency together with the transport code.
  idf_component_register(SRCS ${NODERED_SOURCES}
                         PRIV_REQUIRES hq_integration)
else()
  add_library(hq_nodered STATIC ${NODERED_SOURCES})

  target_include_directories(hq_nodered
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../hq_integration/include
  )

  target_link_libraries(hq_nodered
    PUBLIC hq_integration
  )
endif()
