cmake_minimum_required(VERSION 3.16)

set(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}")

option(HQ_BUILD_TESTS "Build tests" OFF)
option(HQ_BUILD_EXAMPLES "Build examples" OFF)
option(HQ_BUILD_TOOLS "Build host tools" OFF)
set(HQ_DEFCONFIG "" CACHE FILEPATH "Path to defconfig file")

# A profile can also be selected from the environment, which keeps the ESP-IDF
# invocation short (`idf.py` accepts a single -D cache entry):
#   HQ_DEFCONFIG=defconfig/esp.defconfig idf.py -B <dir> -D SDKCONFIG=<dir>/sdkconfig build
if((NOT DEFINED HQ_DEFCONFIG OR HQ_DEFCONFIG STREQUAL "")
   AND DEFINED ENV{HQ_DEFCONFIG} AND NOT "$ENV{HQ_DEFCONFIG}" STREQUAL "")
  set(HQ_DEFCONFIG "$ENV{HQ_DEFCONFIG}")
endif()

if(NOT DEFINED HQ_DEFCONFIG OR HQ_DEFCONFIG STREQUAL "")
  if(ESP_PLATFORM)
    message(WARNING "HQ_DEFCONFIG is not defined. Using default defconfig for ESP platform.")
    set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/esp.defconfig")
  endif()
endif()

if(ESP_PLATFORM)
  # Sets IDF_TARGET, which selects the CAN pins of the escape-room profiles.
  include($ENV{IDF_PATH}/tools/cmake/project.cmake)
  include(${CMAKE_CURRENT_LIST_DIR}/examples/escape_room/esp/target_pins.cmake)
  er_apply_root_target_pins(HQ_DEFCONFIG)
endif()

# Generate and load the project configuration (CONFIG_* variables) before any
# configuration-dependent logic: platform dispatch, Kconfig validation and the
# component registration/list all read it.
include(${CMAKE_CURRENT_LIST_DIR}/cmake/configure.cmake)
include(${HQ_CONFIG_CMAKE})

if(ESP_PLATFORM)
  # ESP-IDF discovers components before its own configuration pass, so the
  # hq_platform components are offered through EXTRA_COMPONENT_DIRS instead of
  # src/CMakeLists.txt. The directory list comes from the single component
  # registry (cmake/hq_components.cmake) and contains only the components that
  # are enabled in the Kconfig configuration: a disabled component is never
  # seen by ESP-IDF, so none of its sources is compiled.
  #
  # src/hal/hq_hal is registered by the registry: ESP-IDF derives the
  # component name from the directory basename, so a directory named `hal`
  # would override the framework `hal` component shipped with ESP-IDF.
  include(${CMAKE_CURRENT_LIST_DIR}/cmake/hq_components.cmake)
  hq_components_esp_dirs(HQ_COMPONENT_DIRS)
  set(EXTRA_COMPONENT_DIRS ${HQ_REPO_ROOT}/main ${HQ_COMPONENT_DIRS})

  # Shared third-party variables (HQ_CJSON_*, HQ_MBEDTLS_*) are consumed by the
  # component CMakeLists.txt files, which ESP-IDF processes inside project():
  # they must be defined before it, exactly as every ESP-IDF example does.
  include(${CMAKE_CURRENT_LIST_DIR}/cmake/modules.cmake)

  project(hq_platform)
else()
  project(hq_platform C)
endif()

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT ESP_PLATFORM)
  if(CONFIG_HQ_PLATFORM_POSIX AND CONFIG_HQ_PLATFORM_ESP)
    message(FATAL_ERROR "Both CONFIG_HQ_PLATFORM_POSIX and CONFIG_HQ_PLATFORM_ESP are enabled")
  endif()

  if(NOT CONFIG_HQ_PLATFORM_POSIX AND NOT CONFIG_HQ_PLATFORM_ESP)
    message(FATAL_ERROR "No platform selected: enable CONFIG_HQ_PLATFORM_POSIX or CONFIG_HQ_PLATFORM_ESP")
  endif()
endif()

if(NOT ESP_PLATFORM)
  include(${CMAKE_CURRENT_LIST_DIR}/cmake/modules.cmake)
endif()

if(HQ_BUILD_TESTS AND NOT ESP_PLATFORM)
  enable_testing()

  set(HQ_UNITY_SUBMODULE_DIR "${CMAKE_CURRENT_LIST_DIR}/tests/unity")
  if(NOT EXISTS "${HQ_UNITY_SUBMODULE_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
      "Unity submodule not found at tests/unity. Run: git submodule update --init --recursive"
    )
  endif()

  add_subdirectory(${HQ_UNITY_SUBMODULE_DIR} ${CMAKE_BINARY_DIR}/unity)
endif()

if(NOT ESP_PLATFORM)
  if(CONFIG_HQ_PLATFORM_POSIX)
    include(cmake/posix.cmake)
  else()
    include(cmake/esp.cmake)
  endif()
endif()

if(ESP_PLATFORM)
  # For ESP-IDF, components are registered in their own CMakeLists.txt
  # ESP-IDF will automatically find and build them
else()
  add_subdirectory(src)

  # Product extension point (ARCH-32): the product's own CMakeLists.txt
  # registers its components (hq_register_component with an absolute DIR and
  # its own Kconfig symbol) and may add targets, without any file under this
  # repository being edited. See docs/PRODUCT_EXTENSION.md.
  if(DEFINED HQ_PRODUCT_DIR AND NOT HQ_PRODUCT_DIR STREQUAL ""
     AND EXISTS "${HQ_PRODUCT_DIR}/CMakeLists.txt")
    include(${CMAKE_CURRENT_LIST_DIR}/cmake/hq_components.cmake)
    add_subdirectory(${HQ_PRODUCT_DIR} ${CMAKE_BINARY_DIR}/product)
  endif()

  if(HQ_BUILD_TESTS)
    add_subdirectory(tests)
  endif()

  if(HQ_BUILD_EXAMPLES)
    add_subdirectory(examples)
  endif()

  if(HQ_BUILD_TOOLS)
    add_subdirectory(tools)
  endif()
endif()
