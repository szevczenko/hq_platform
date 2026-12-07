set(OTA_HTTP_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${HQ_CONFIG_DIR}
)

# The HTTP transport is the only part of the OTA feature that needs Mongoose.
# hq_osal is the public dependency (the public header exposes the OSAL OTA
# descriptor and status types); mongoose is used by the implementation only, so
# it stays private and a consumer never sees mongoose.h through this component.
if(ESP_PLATFORM)
  idf_component_register(
    SRCS "hq_ota_http.c"
    INCLUDE_DIRS ${OTA_HTTP_PUBLIC_INCLUDES}
    REQUIRES hq_osal
    PRIV_REQUIRES hq_mongoose
  )
else()
  add_library(hq_ota_http STATIC hq_ota_http.c)
  target_include_directories(hq_ota_http PUBLIC ${OTA_HTTP_PUBLIC_INCLUDES})
  target_link_libraries(hq_ota_http PUBLIC hq_osal PRIVATE hq_mongoose)
endif()
