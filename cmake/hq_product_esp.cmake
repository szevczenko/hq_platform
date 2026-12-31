# One-include setup for an ESP-IDF project consuming hq_platform and, optionally,
# a product outside the platform repository.
#
# Inputs:
#   HQ_REPO_ROOT   — absolute path to the hq_platform repository (required)
#   HQ_DEFCONFIG   — absolute path to the project defconfig (required)
#   HQ_PRODUCT_DIR — absolute path to the product directory (optional)
#   HQ_COMPONENTS  — optional component subset; defaults to all enabled components
#
# Output:
#   HQ_COMPONENT_DIRS — enabled platform and product directories for
#                       EXTRA_COMPONENT_DIRS

include_guard(GLOBAL)

if(NOT DEFINED HQ_REPO_ROOT OR HQ_REPO_ROOT STREQUAL "")
  message(FATAL_ERROR
    "cmake/hq_product_esp.cmake: HQ_REPO_ROOT must be set to the hq_platform "
    "repository root before including this file.")
endif()
if(NOT DEFINED HQ_DEFCONFIG OR HQ_DEFCONFIG STREQUAL "")
  message(FATAL_ERROR
    "cmake/hq_product_esp.cmake: HQ_DEFCONFIG must be set to the project "
    "defconfig before including this file.")
endif()

include("${HQ_REPO_ROOT}/cmake/configure.cmake")
include("${HQ_CONFIG_CMAKE}")
include("${HQ_REPO_ROOT}/cmake/esp.cmake")
include("${HQ_REPO_ROOT}/cmake/modules.cmake")
include("${HQ_REPO_ROOT}/cmake/hq_components.cmake")

if(DEFINED HQ_PRODUCT_DIR AND NOT HQ_PRODUCT_DIR STREQUAL ""
   AND EXISTS "${HQ_PRODUCT_DIR}/CMakeLists.txt")
  include("${HQ_PRODUCT_DIR}/CMakeLists.txt")
endif()

if(DEFINED HQ_COMPONENTS AND NOT "${HQ_COMPONENTS}" STREQUAL "")
  hq_components_esp_dirs(HQ_COMPONENT_DIRS COMPONENTS ${HQ_COMPONENTS})
else()
  hq_components_esp_dirs(HQ_COMPONENT_DIRS)
endif()
