set(CMD_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${HQ_CONFIG_DIR}
)

get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

set(CMD_EMBEDDED_CLI_DIR ${CMAKE_CURRENT_LIST_DIR}/../../../third_party/embedded-cli)
set(CMD_LITTLEFS_DIR ${HQ_REPO_ROOT}/third_party/littlefs)
set(CMD_OSAL_POSIX_DIR ${HQ_REPO_ROOT}/src/core/hq_osal/posix)
set(CMD_OSAL_ESP_DIR ${HQ_REPO_ROOT}/src/core/hq_osal/esp)

set(CMD_PRIVATE_INCLUDES
  ${CMD_EMBEDDED_CLI_DIR}/lib/include
)

file(GLOB CMD_COMMON_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/*.c
)

# Core commands: implemented with the platform core (OSAL) only, so they are
# always part of hq_cmd. Module commands (commands/hq_cmd_<module>.c) are added
# below, one Kconfig gate each.
set(CMD_COMMAND_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/commands/hq_cmd_hello.c
  ${CMAKE_CURRENT_SOURCE_DIR}/commands/hq_cmd_fs.c
)

if(CONFIG_HQ_PLATFORM_POSIX)
  file(GLOB CMD_PLATFORM_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/platforms/posix/*.c
  )
  set(CMD_PLATFORM_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/platforms/posix
    ${CMD_OSAL_POSIX_DIR}
    ${CMD_LITTLEFS_DIR}
    ${CMD_LITTLEFS_DIR}/bd
  )
elseif(CONFIG_HQ_PLATFORM_ESP OR ESP_PLATFORM)
  file(GLOB CMD_PLATFORM_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/platforms/esp/*.c
  )
  set(CMD_PLATFORM_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}/platforms/esp
    ${CMD_OSAL_ESP_DIR}
    ${CMD_LITTLEFS_DIR}
  )
endif()

# hq_cmd is a diagnostic tool that depends only on the core platform (OSAL).
# The commands of a module are compiled into hq_cmd only when that module is
# enabled in the configuration, so the command set follows the defconfig and a
# core-only image builds hq_cmd with the core commands alone. Nothing ever
# depends on hq_cmd: the dependency always points from the tool down to the
# module, which keeps the component graph acyclic.
#
# ESP-IDF evaluates a component CMakeLists.txt twice: once in a separate CMake
# script while expanding the component requirements, before the generated
# Kconfig variables are loaded, and once for the real configuration. Both passes
# must see the same module gates, otherwise the real pass adds a command source
# without the include paths and requirements of the module it drives (or asks
# for a module the early pass never saw). cmake/configure.cmake exports the
# generated fragment path in HQ_CONFIG_CMAKE so the early pass reads the same
# Kconfig symbols - the same pattern as src/connectivity/hq_net/CMakeLists.txt.
if(NOT DEFINED CONFIG_HQ_CMD AND DEFINED ENV{HQ_CONFIG_CMAKE})
  include("$ENV{HQ_CONFIG_CMAKE}")
endif()

set(CMD_DEPENDENCIES hq_osal)

if(CONFIG_HQ_WIFI)
  list(APPEND CMD_COMMAND_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/commands/hq_cmd_wifi.c
  )
  list(APPEND CMD_DEPENDENCIES hq_wifi)
endif()

if(CONFIG_HQ_MQTT)
  list(APPEND CMD_COMMAND_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/commands/hq_cmd_mqtt.c
  )
  list(APPEND CMD_DEPENDENCIES hq_mqtt)
endif()

if(CONFIG_HQ_THINGSBOARD)
  list(APPEND CMD_COMMAND_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/commands/hq_cmd_tb.c
  )
  # The command provider speaks the integration-neutral API (hq_integration);
  # the selected integration component provides its implementation.
  list(APPEND CMD_DEPENDENCIES hq_thingsboard hq_integration)
endif()

if(CONFIG_HQ_CAN)
  list(APPEND CMD_COMMAND_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/commands/hq_cmd_can.c
  )
  list(APPEND CMD_DEPENDENCIES hq_can)
endif()

if(CONFIG_CMD_ESP_OUTPUT_UART)
  list(APPEND CMD_DEPENDENCIES driver)
endif()

set(CMD_ALL_SOURCES
  ${CMD_COMMON_SOURCES}
  ${CMD_COMMAND_SOURCES}
  ${CMD_PLATFORM_SOURCES}
  ${CMD_EMBEDDED_CLI_DIR}/lib/src/embedded_cli.c
)

if(ESP_PLATFORM)
  idf_component_register(SRCS ${CMD_ALL_SOURCES}
                         INCLUDE_DIRS ${CMD_PUBLIC_INCLUDES}
                         PRIV_INCLUDE_DIRS ${CMD_PRIVATE_INCLUDES} ${CMD_PLATFORM_INCLUDES}
                         REQUIRES ${CMD_DEPENDENCIES})
else()
  add_library(hq_cmd STATIC ${CMD_ALL_SOURCES})
  target_include_directories(hq_cmd
    PUBLIC ${CMD_PUBLIC_INCLUDES}
    PRIVATE ${CMD_PRIVATE_INCLUDES} ${CMD_PLATFORM_INCLUDES}
  )

  # POSIX library names carry the `hq_` prefix even for the components whose
  # ESP-IDF component name has none (osal -> hq_osal, wifi -> hq_wifi,
  # hq_mqtt -> hq_mqtt, thingsboard -> hq_thingsboard).
  set(CMD_POSIX_LIBRARIES "")
  foreach(_dependency ${CMD_DEPENDENCIES})
    if(TARGET hq_${_dependency})
      list(APPEND CMD_POSIX_LIBRARIES hq_${_dependency})
    else()
      list(APPEND CMD_POSIX_LIBRARIES ${_dependency})
    endif()
  endforeach()

  target_link_libraries(hq_cmd PUBLIC ${CMD_POSIX_LIBRARIES})

  unset(CMD_POSIX_LIBRARIES)
  unset(_dependency)
endif()
