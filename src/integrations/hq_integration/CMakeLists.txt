# hq_integration — integration interface (integrations layer)
#
# Header-only contract component: it carries hq_integration.h and no source
# file. The selected integration component (hq_thingsboard or hq_homeassistant
# today, nodered_bridge later) implements the functions declared in the header;
# the interface itself contains no implementation, so enabling it adds no code
# to the image.
#
# The component is registered only when CONFIG_HQ_INTEGRATION_API is enabled
# (cmake/hq_components.cmake). The symbol defaults to y and has no prompt: the
# contract is part of the platform in every profile, including the profiles
# that select HQ_INTEGRATION_NONE.

set(HQ_INTEGRATION_INCLUDE_DIRS
  ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(ESP_PLATFORM)
  idf_component_register(INCLUDE_DIRS ${HQ_INTEGRATION_INCLUDE_DIRS})
else()
  # INTERFACE target: consumers get the include directory, nothing is linked.
  add_library(hq_integration INTERFACE)
  target_include_directories(hq_integration INTERFACE
    ${HQ_INTEGRATION_INCLUDE_DIRS}
  )
endif()
