# hq_net: IP connectivity service with a Kconfig-selected link backend.
#
# The service sources are backend independent (hq_net.c); exactly the backends
# enabled in the configuration are compiled in. A configuration without a
# backend cannot enable HQ_NET (Kconfig) and the component is then not
# registered at all, so a no-network image contains no hq_net target.

set(HQ_NET_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${HQ_CONFIG_DIR}
)

set(HQ_NET_PRIVATE_INCLUDES
  ${CMAKE_CURRENT_SOURCE_DIR}/private
)

set(HQ_NET_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/hq_net.c
)

set(HQ_NET_BACKEND_REQUIRES "")
set(HQ_NET_BACKEND_LIBRARIES "")

# ESP-IDF evaluates a component CMakeLists.txt twice: once in a separate
# CMake script while expanding the component requirements, before the
# generated Kconfig variables are loaded, and once for the real configuration.
# The Wi-Fi source and its `hq_wifi` requirement must already be declared in the
# first pass, otherwise the real pass adds the source without the include path
# of the Wi-Fi component. cmake/configure.cmake exports the generated fragment
# path in HQ_CONFIG_CMAKE so the early pass reads the same Kconfig symbols; a
# Wi-Fi-less ESP image therefore never asks for the hq_wifi component, not even
# during the requirements expansion.
if(NOT DEFINED CONFIG_HQ_NET_WIFI AND DEFINED ENV{HQ_CONFIG_CMAKE})
  include("$ENV{HQ_CONFIG_CMAKE}")
endif()

if(CONFIG_HQ_NET_WIFI)
  list(APPEND HQ_NET_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/backends/wifi/hq_net_backend_wifi.c
  )
  list(APPEND HQ_NET_BACKEND_REQUIRES hq_wifi)
  list(APPEND HQ_NET_BACKEND_LIBRARIES hq_wifi)
endif()

if(CONFIG_HQ_NET_ETH)
  list(APPEND HQ_NET_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/backends/eth/hq_net_backend_eth.c
  )
endif()

# A configuration that enables the service without a compiled backend is a
# configuration error; never let it fail at link time. The check is skipped in
# the ESP-IDF requirements-expansion pass, where the CONFIG_* variables do not
# exist yet.
if(DEFINED CONFIG_HQ_NET AND CONFIG_HQ_NET
   AND NOT CONFIG_HQ_NET_WIFI AND NOT CONFIG_HQ_NET_ETH)
  message(FATAL_ERROR
    "hq_net: CONFIG_HQ_NET is enabled but no backend is selected.\n"
    "Enable CONFIG_HQ_NET_WIFI or CONFIG_HQ_NET_ETH (src/connectivity/hq_net/Kconfig).")
endif()

if(ESP_PLATFORM)
  idf_component_register(
    SRCS ${HQ_NET_SOURCES}
    INCLUDE_DIRS ${HQ_NET_PUBLIC_INCLUDES}
    PRIV_INCLUDE_DIRS ${HQ_NET_PRIVATE_INCLUDES}
    REQUIRES hq_osal
    PRIV_REQUIRES ${HQ_NET_BACKEND_REQUIRES}
  )
else()
  add_library(hq_net STATIC ${HQ_NET_SOURCES})
  target_include_directories(hq_net
    PUBLIC ${HQ_NET_PUBLIC_INCLUDES}
    PRIVATE ${HQ_NET_PRIVATE_INCLUDES}
  )
  target_link_libraries(hq_net
    PUBLIC hq_osal
    PRIVATE ${HQ_NET_BACKEND_LIBRARIES}
  )
endif()
