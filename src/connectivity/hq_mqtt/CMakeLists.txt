set(HQ_MQTT_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${HQ_CONFIG_DIR}
)

# hq_mqtt owns the transport-independent MQTT application layer (mqtt_app) and
# its broker configuration (mqtt_config). The network transport lives behind
# the private backend contract (private/mqtt_backend.h), so the public headers
# never include a backend header - in particular never mongoose.h.
set(HQ_MQTT_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/mqtt_app.c
  ${CMAKE_CURRENT_SOURCE_DIR}/mqtt_config.c
)

set(HQ_MQTT_PRIVATE_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/private
)

# Exactly one backend is compiled, selected by Kconfig (choice HQ_MQTT_BACKEND).
# A configuration without a usable backend is rejected here, at configure time,
# instead of failing at link time.
#
# ESP-IDF evaluates a component CMakeLists.txt twice: once while expanding the
# component requirements, before the generated Kconfig variables exist, and
# once for the real configuration. An undefined CONFIG_HQ_MQTT_BACKEND_* is
# therefore the requirements-expansion pass, not an invalid configuration: the
# real pass performs the validation below.
if(CONFIG_HQ_MQTT_BACKEND_MONGOOSE OR NOT DEFINED CONFIG_HQ_MQTT_BACKEND_MONGOOSE)
  list(APPEND HQ_MQTT_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/backends/mongoose/mqtt_backend_mongoose.c
  )
  set(HQ_MQTT_BACKEND_PRIV_REQUIRES hq_mongoose)
  set(HQ_MQTT_BACKEND_LIBRARIES hq_mongoose)
else()
  message(FATAL_ERROR
    "hq_mqtt: CONFIG_HQ_MQTT is enabled but no MQTT backend is selected.\n"
    "Enable CONFIG_HQ_MQTT_BACKEND_MONGOOSE (see src/connectivity/hq_mqtt/Kconfig).")
endif()

if(ESP_PLATFORM)
  # hq_osal is the public dependency; the transport backend (hq_mongoose) and json
  # (cJSON, used by mqtt_config) are implementation details, so a consumer of
  # hq_mqtt never inherits mongoose.h or its include path.
  idf_component_register(
    SRCS ${HQ_MQTT_SOURCES}
    INCLUDE_DIRS ${HQ_MQTT_PUBLIC_INCLUDES}
    PRIV_INCLUDE_DIRS ${HQ_MQTT_PRIVATE_INCLUDES}
    REQUIRES hq_osal
    PRIV_REQUIRES ${HQ_MQTT_BACKEND_PRIV_REQUIRES} json
  )
else()
  list(APPEND HQ_MQTT_PRIVATE_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../hq_mongoose
    ${HQ_CJSON_INCLUDE_DIRS}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    list(APPEND HQ_MQTT_PRIVATE_INCLUDES
      ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/posix
    )
  elseif(CONFIG_HQ_PLATFORM_ESP)
    list(APPEND HQ_MQTT_PRIVATE_INCLUDES
      ${CMAKE_CURRENT_SOURCE_DIR}/../../core/hq_osal/esp
    )
  endif()

  add_library(hq_mqtt STATIC ${HQ_MQTT_SOURCES})

  target_include_directories(hq_mqtt
    PUBLIC ${HQ_MQTT_PUBLIC_INCLUDES}
    PRIVATE ${HQ_MQTT_PRIVATE_INCLUDES}
  )

  target_link_libraries(hq_mqtt
    PUBLIC hq_osal hq_cjson
    PRIVATE ${HQ_MQTT_BACKEND_LIBRARIES}
  )
endif()
