set(OSAL_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${HQ_CONFIG_DIR}
)

set(OSAL_LITTLEFS_DIR ${CMAKE_CURRENT_LIST_DIR}/../../../third_party/littlefs)

file(GLOB OSAL_COMMON_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/common/*.c
)

if(CONFIG_HQ_PLATFORM_POSIX)
  file(GLOB OSAL_PLATFORM_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/posix/*.c
  )
  set(OSAL_PLATFORM_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/posix
    ${CMAKE_CURRENT_SOURCE_DIR}/common
    ${OSAL_LITTLEFS_DIR}
    ${OSAL_LITTLEFS_DIR}/bd
  )
  set(OSAL_LITTLEFS_SOURCES
    ${OSAL_LITTLEFS_DIR}/lfs.c
    ${OSAL_LITTLEFS_DIR}/lfs_util.c
    ${OSAL_LITTLEFS_DIR}/bd/lfs_filebd.c
  )
elseif(CONFIG_HQ_PLATFORM_ESP OR ESP_PLATFORM)
  file(GLOB OSAL_PLATFORM_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/esp/*.c
  )
  file(GLOB OSAL_ESP_LITTLEFS_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/esp/littlefs_impl/*.c
  )
  set(OSAL_PLATFORM_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/esp
    ${CMAKE_CURRENT_SOURCE_DIR}/esp/littlefs_impl
    ${CMAKE_CURRENT_SOURCE_DIR}/common
    ${OSAL_LITTLEFS_DIR}
  )
  set(OSAL_LITTLEFS_SOURCES
    ${OSAL_LITTLEFS_DIR}/lfs.c
    ${OSAL_LITTLEFS_DIR}/lfs_util.c
    ${OSAL_ESP_LITTLEFS_SOURCES}
  )
endif()

set(OSAL_ALL_SOURCES ${OSAL_COMMON_SOURCES} ${OSAL_PLATFORM_SOURCES} ${OSAL_LITTLEFS_SOURCES})

if(ESP_PLATFORM)
  # The platform implementation headers (osal_impl_*.h) are included from the
  # public OSAL headers and expose FreeRTOS handle types, so `freertos` is a
  # public (REQUIRES) dependency.  Everything else is used only by the
  # implementation and stays private (PRIV_REQUIRES).
  #
  # OSAL has no connectivity dependency: the HTTP OTA transport that uses
  # Mongoose lives in the hq_ota_http component, and the OTA slot
  # implementation verifies the image checksum with the internal SHA-256 core
  # in src/core/hq_osal/common.
  idf_component_register(SRCS ${OSAL_ALL_SOURCES}
                         INCLUDE_DIRS ${OSAL_PUBLIC_INCLUDES} ${OSAL_PLATFORM_INCLUDES}
                         REQUIRES freertos
                         PRIV_REQUIRES app_update bootloader_support efuse esp_app_format esp_partition vfs spi_flash
                         KCONFIG ${COMPONENT_DIR}/esp/littlefs_impl/Kconfig)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE LFS_CONFIG=lfs_config.h)
else()
  add_library(hq_osal STATIC ${OSAL_ALL_SOURCES})
  target_include_directories(hq_osal
    PUBLIC ${OSAL_PUBLIC_INCLUDES} ${OSAL_PLATFORM_INCLUDES}
  )
endif()
