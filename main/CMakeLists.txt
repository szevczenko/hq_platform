# The root ESP-IDF project builds the hq_cmd demo application
# (examples/common/cmd_demo.c), so it needs the CLI component: a configuration
# without CONFIG_HQ_CMD is rejected here, at configure time, instead of failing
# with an unresolved component later.
#
# ESP-IDF expands the component requirements in a separate CMake script, before
# the generated Kconfig fragment is loaded; cmake/configure.cmake exports its
# path in HQ_CONFIG_CMAKE so the early pass reads the same symbols.
if(NOT DEFINED CONFIG_HQ_CMD AND DEFINED ENV{HQ_CONFIG_CMAKE})
  include("$ENV{HQ_CONFIG_CMAKE}")
endif()

if(NOT CONFIG_HQ_CMD)
  message(FATAL_ERROR
    "The root ESP-IDF project builds the hq_cmd demo and requires CONFIG_HQ_CMD=y.\n"
    "Select a profile that enables the CLI (e.g. defconfig/esp.defconfig) or build "
    "one of the example projects in examples/esp instead.")
endif()

idf_component_register(
  SRCS ${CMAKE_CURRENT_LIST_DIR}/../examples/common/cmd_demo.c
  INCLUDE_DIRS .
  REQUIRES hq_cmd hq_osal
)
