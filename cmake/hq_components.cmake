# cmake/hq_components.cmake — Kconfig-driven component registration
#
# This file is the single source of truth for the hq_platform component list.
# Every component is declared exactly once, together with the Kconfig symbol
# that enables it:
#
#   hq_register_component(<name>
#                         DIR <directory>          # component directory (repo-root relative)
#                         [ESP_DIR <directory>]    # ESP-IDF entry directory, when different
#                         SYMBOL <Kconfig symbol>) # e.g. HQ_OSAL
#
# A component is registered only when its Kconfig symbol is enabled in the
# generated configuration (CONFIG_<symbol> == ON in the hq_config.cmake
# fragment produced by cmake/configure.cmake):
#
#   * Host/POSIX tree (src/CMakeLists.txt): hq_register_component() calls
#     add_subdirectory() for the enabled component immediately and does
#     nothing for a disabled one — no target, no source file, no include path
#     of a disabled component reaches the build.
#   * ESP-IDF (project CMakeLists.txt of the root project and of the
#     examples): hq_register_component() only records the component; the
#     directories of the enabled components are returned by
#     hq_components_esp_dirs() and used as EXTRA_COMPONENT_DIRS. A disabled
#     component directory is never offered to ESP-IDF, so its CMakeLists.txt
#     (and with it its idf_component_register() call) is never executed: the
#     component is absent from the ESP-IDF build as well.
#
# An enabled component may only depend on enabled components. The Kconfig
# `depends on` graph enforces this closure, so an inconsistent configuration
# (a REQUIRES entry pointing at a disabled component) fails at CMake/ESP-IDF
# configuration time — never at link time.
#
# Required input (see cmake/configure.cmake):
#   HQ_CONFIG_CMAKE  — generated CMake configuration fragment (must be loaded)
#   HQ_REPO_ROOT     — repository root (defaults to the parent of this file)
#
# See docs/HQ_PLATFORM_BUILD_SYSTEM.md §15 "Component selection".

include_guard(GLOBAL)

if(NOT DEFINED HQ_REPO_ROOT OR HQ_REPO_ROOT STREQUAL "")
  get_filename_component(HQ_REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
endif()

# hq_component_enabled(<symbol> <out_var>)
#
# Evaluate the Kconfig gate of a component. Fails at configure time when the
# configuration has not been generated/loaded or when the symbol does not
# exist in the Kconfig tree, so a typo can never silently disable a component.
function(hq_component_enabled symbol out_var)
  if(NOT DEFINED HQ_CONFIG_CMAKE OR HQ_CONFIG_CMAKE STREQUAL "")
    message(FATAL_ERROR
      "cmake/hq_components.cmake: the Kconfig configuration is not loaded.\n"
      "Include cmake/configure.cmake and the generated \${HQ_CONFIG_CMAKE} "
      "before including cmake/hq_components.cmake.")
  endif()

  if(NOT DEFINED CONFIG_${symbol})
    message(FATAL_ERROR
      "cmake/hq_components.cmake: unknown Kconfig symbol '${symbol}'.\n"
      "Every component must be gated by a boolean symbol declared in the "
      "Kconfig tree (${HQ_REPO_ROOT}/Kconfig) and present in "
      "${HQ_CONFIG_CMAKE}.")
  endif()

  if(CONFIG_${symbol})
    set(${out_var} TRUE PARENT_SCOPE)
  else()
    set(${out_var} FALSE PARENT_SCOPE)
  endif()
endfunction()

# hq_register_component(<name> DIR <dir> [ESP_DIR <dir>] SYMBOL <symbol>)
#
# Declare a component and register it only when its Kconfig symbol is enabled.
# Host/POSIX builds register the component immediately (add_subdirectory);
# ESP-IDF builds record it and pick it up through hq_components_esp_dirs().
function(hq_register_component name)
  cmake_parse_arguments(ARG "" "DIR;ESP_DIR;SYMBOL" "" ${ARGN})

  if(ARG_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR
      "hq_register_component(${name}): unknown arguments '${ARG_UNPARSED_ARGUMENTS}'")
  endif()
  if(NOT ARG_DIR)
    message(FATAL_ERROR "hq_register_component(${name}): DIR is required")
  endif()
  if(NOT ARG_SYMBOL)
    message(FATAL_ERROR "hq_register_component(${name}): SYMBOL is required")
  endif()

  get_property(_declared GLOBAL PROPERTY HQ_COMPONENT_NAMES)
  if(name IN_LIST _declared)
    message(FATAL_ERROR
      "hq_register_component: component '${name}' is declared twice.")
  endif()

  # Directories are declared relative to the repository root so the list stays
  # readable; resolve them once here.
  if(IS_ABSOLUTE "${ARG_DIR}")
    set(_dir "${ARG_DIR}")
  else()
    get_filename_component(_dir "${HQ_REPO_ROOT}/${ARG_DIR}" ABSOLUTE)
  endif()
  if(ARG_ESP_DIR)
    if(IS_ABSOLUTE "${ARG_ESP_DIR}")
      set(_esp_dir "${ARG_ESP_DIR}")
    else()
      get_filename_component(_esp_dir "${HQ_REPO_ROOT}/${ARG_ESP_DIR}" ABSOLUTE)
    endif()
  else()
    set(_esp_dir "${_dir}")
  endif()

  hq_component_enabled("${ARG_SYMBOL}" _enabled)

  set_property(GLOBAL APPEND PROPERTY HQ_COMPONENT_NAMES "${name}")
  set_property(GLOBAL APPEND PROPERTY HQ_COMPONENT_DIRS "${_dir}")
  set_property(GLOBAL APPEND PROPERTY HQ_COMPONENT_ESP_DIRS "${_esp_dir}")
  set_property(GLOBAL APPEND PROPERTY HQ_COMPONENT_SYMBOLS "${ARG_SYMBOL}")

  if(_enabled)
    set_property(GLOBAL APPEND PROPERTY HQ_COMPONENT_ENABLED_NAMES "${name}")
  endif()

  # Host/POSIX tree: register the enabled component right away. ESP-IDF
  # performs the registration itself from EXTRA_COMPONENT_DIRS (see
  # hq_components_esp_dirs()), because component discovery happens before the
  # framework configuration pass.
  if(_enabled AND NOT ESP_PLATFORM)
    get_filename_component(_dir_name "${_dir}" NAME)
    add_subdirectory("${_dir}" "${CMAKE_CURRENT_BINARY_DIR}/${_dir_name}")
  endif()
endfunction()

# hq_components_esp_dirs(<out_var> [COMPONENTS <name>...])
#
# Return the ESP-IDF component directories (absolute paths) to be used as
# EXTRA_COMPONENT_DIRS:
#
#   * without COMPONENTS: every component enabled in the configuration
#     (the root project's "build everything that is enabled" behaviour);
#   * with COMPONENTS: the named subset, still gated by the configuration.
#
# Naming a disabled component is a configuration error: the requesting
# project cannot work without it.
function(hq_components_esp_dirs out_var)
  cmake_parse_arguments(ARG "" "" "COMPONENTS" ${ARGN})

  if(ARG_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR
      "hq_components_esp_dirs(${out_var}): unknown arguments '${ARG_UNPARSED_ARGUMENTS}'")
  endif()

  get_property(_names GLOBAL PROPERTY HQ_COMPONENT_NAMES)
  get_property(_dirs GLOBAL PROPERTY HQ_COMPONENT_ESP_DIRS)
  get_property(_symbols GLOBAL PROPERTY HQ_COMPONENT_SYMBOLS)

  if(ARG_COMPONENTS)
    set(_selected ${ARG_COMPONENTS})
    set(_strict TRUE)
  else()
    set(_selected ${_names})
    set(_strict FALSE)
  endif()

  set(_result "")
  foreach(_name ${_selected})
    list(FIND _names "${_name}" _index)
    if(_index EQUAL -1)
      message(FATAL_ERROR
        "hq_components_esp_dirs: unknown component '${_name}'.\n"
        "Known components: ${_names}")
    endif()

    list(GET _symbols ${_index} _symbol)
    hq_component_enabled("${_symbol}" _enabled)
    if(NOT _enabled)
      if(_strict)
        message(FATAL_ERROR
          "hq_components_esp_dirs: component '${_name}' is not enabled by the "
          "current configuration (CONFIG_${_symbol}=n).\n"
          "Enable it in the selected defconfig (${HQ_CONFIG_CMAKE}) or stop "
          "requesting it.")
      endif()
      continue()
    endif()

    list(GET _dirs ${_index} _dir)
    list(APPEND _result "${_dir}")
  endforeach()

  set(${out_var} "${_result}" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# The component list — the one and only place it is maintained.
#
# Order matters only for readability: components are independent build units,
# their dependencies are expressed by the per-component CMakeLists.txt files.
#
# Every component carries the `hq_` prefix: the ESP-IDF component name (the
# directory basename) then never collides with a component shipped by the
# framework, and the same name is used by both build branches (the POSIX
# library target is the component name). See
# docs/HQ_PLATFORM_BUILD_SYSTEM.md §16 "Component naming".
#
# name                  DIR                  ESP_DIR                SYMBOL
# --------------------- -------------------- ---------------------- -----------------------
hq_register_component(hq_osal             DIR src/core/hq_osal                          SYMBOL HQ_OSAL)
# ESP-IDF derives a component name from the directory basename, so the HAL
# component lives in src/hal/hq_hal (registering a directory named `hal` would
# override the framework `hal` component).
hq_register_component(hq_hal              DIR src/hal/hq_hal                            SYMBOL HQ_HAL)
# Fieldbus layer: CAN service on top of the CAN HAL (hal_can.h).
hq_register_component(hq_can              DIR src/fieldbus/hq_can                       SYMBOL HQ_CAN)
hq_register_component(hq_j1939            DIR src/fieldbus/hq_j1939                     SYMBOL HQ_J1939)
hq_register_component(hq_canopen          DIR src/fieldbus/hq_canopen                   SYMBOL HQ_CANOPEN)
hq_register_component(hq_storage          DIR src/core/hq_storage                       SYMBOL HQ_STORAGE)
hq_register_component(hq_app_services     DIR src/core/hq_app_services                  SYMBOL HQ_APP_SERVICES)
hq_register_component(hq_input            DIR src/io/hq_input                           SYMBOL HQ_INPUT)
hq_register_component(hq_output           DIR src/io/hq_output                          SYMBOL HQ_OUTPUT)
# Pure domain logic: no I/O, no component dependency. The clock and the
# persistent manual-mode flag are injected through the public header.
hq_register_component(hq_liveness          DIR src/domain/hq_liveness                     SYMBOL HQ_LIVENESS)
# Header-only descriptor types consumed by contract-generated entity tables.
hq_register_component(hq_entity            DIR src/domain/hq_entity                       SYMBOL HQ_ENTITY)
hq_register_component(hq_entity_blocks     DIR src/domain/hq_entity_blocks                SYMBOL HQ_ENTITY_BLOCKS)
# Escape-room puzzle API (vtable, state machine, static puzzle list, startup
# configuration loading). Pure domain logic as well: the I/O channels, the
# configuration store and the transport are injected by the profile.
hq_register_component(hq_puzzle           DIR src/domain/hq_puzzle                      SYMBOL HQ_PUZZLE)
hq_register_component(hq_wifi             DIR src/connectivity/hq_wifi                  SYMBOL HQ_WIFI)
hq_register_component(hq_mongoose         DIR src/connectivity/hq_mongoose              SYMBOL HQ_MONGOOSE)
hq_register_component(hq_mqtt             DIR src/connectivity/hq_mqtt                  SYMBOL HQ_MQTT)
hq_register_component(hq_ota_http         DIR src/connectivity/hq_ota_http              SYMBOL HQ_OTA_HTTP)
hq_register_component(hq_net              DIR src/connectivity/hq_net                   SYMBOL HQ_NET)
# Header-only contract of the integrations layer (hq_integration.h): the
# selected integration implements it. It contains no code and is enabled in
# every profile.
hq_register_component(hq_integration      DIR src/integrations/hq_integration           SYMBOL HQ_INTEGRATION_API)
hq_register_component(hq_thingsboard      DIR src/integrations/hq_thingsboard           SYMBOL HQ_THINGSBOARD)
# Second integration implementing the same contract (Home Assistant MQTT
# discovery). The HQ_INTEGRATION choice makes the two mutually exclusive, so a
# configuration enables at most one of them.
hq_register_component(hq_homeassistant    DIR src/integrations/hq_homeassistant         SYMBOL HQ_HOMEASSISTANT)
# Third integration of the same contract (Node-RED bridge, hq/v1 topic
# contract). The HQ_INTEGRATION choice keeps the three mutually exclusive.
hq_register_component(hq_nodered          DIR src/integrations/hq_nodered               SYMBOL HQ_NODERED)
hq_register_component(hq_can_gateway      DIR src/integrations/hq_can_gateway           SYMBOL HQ_CAN_GATEWAY)
# Typed entity table adapters over MQTT and contract-generated CANopen ODs.
hq_register_component(hq_entity_mqtt      DIR src/integrations/hq_entity_mqtt           SYMBOL HQ_ENTITY_MQTT)
hq_register_component(hq_entity_canopen   DIR src/integrations/hq_entity_canopen        SYMBOL HQ_ENTITY_CANOPEN)
hq_register_component(hq_cmd              DIR src/tools/hq_cmd                          SYMBOL HQ_CMD)
hq_register_component(hq_wifi_provisioning DIR src/connectivity/hq_wifi_provisioning     SYMBOL HQ_WIFI_PROVISIONING)

# Report the result so the configured component set is visible in the CMake
# log (and in CI output) without inspecting the build tree.
get_property(_enabled_names GLOBAL PROPERTY HQ_COMPONENT_ENABLED_NAMES)
get_property(_all_names GLOBAL PROPERTY HQ_COMPONENT_NAMES)
set(_disabled_names "")
foreach(_name ${_all_names})
  if(NOT _name IN_LIST _enabled_names)
    list(APPEND _disabled_names ${_name})
  endif()
endforeach()
message(STATUS "Components enabled:  ${_enabled_names}")
if(_disabled_names)
  message(STATUS "Components disabled: ${_disabled_names}")
endif()

unset(_all_names)
unset(_enabled_names)
unset(_disabled_names)
unset(_name)
