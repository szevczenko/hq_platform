#
# codegen.cmake - contract code generation
#
# contracts/ is the source of truth for the device model and the MQTT topic
# namespace:
#
#   contracts/devices/<id>.yaml     one device: entity instances, commands, parameters
#   contracts/devices/schema.json   JSON Schema of a device descriptor
#   contracts/entities/<type>.yaml  entity type definitions referenced by the devices
#   contracts/entities/schema.json  JSON Schema of an entity type descriptor
#   contracts/mqtt.asyncapi.yaml    AsyncAPI 3 topic and payload contract
#
# tools/codegen/generate.py turns them into C headers with the entity and topic
# identifiers and a metadata skeleton. The headers are generated into the build
# directory (HQ_CODEGEN_OUT_DIR, <build>/gen by default) and never into the
# repository: a generated file in the tree is a file that can be edited by hand
# and drift away from the contract.
#
# Usage:
#
#   include(${HQ_REPO_ROOT}/cmake/codegen.cmake)
#   hq_codegen_require_python()
#   hq_codegen_contract_header(${HQ_REPO_ROOT}/contracts/devices/puzzle_rfid.yaml HQ_CONTRACT_HEADER)
#
#   add_executable(demo demo.c ${HQ_CONTRACT_HEADER})
#   target_include_directories(demo PRIVATE ${HQ_CODEGEN_OUT_DIR})
#
# The generated header is listed as a source of the target, so the generator
# runs before the compiler and a contract change triggers a regeneration.

set(HQ_CODEGEN_OUT_DIR "${CMAKE_BINARY_DIR}/gen" CACHE PATH
    "Directory for the headers generated from contracts/")

set(HQ_CONTRACTS_DIR "${HQ_REPO_ROOT}/contracts")
set(HQ_DEVICE_CONTRACTS_DIR "${HQ_CONTRACTS_DIR}/devices")
set(HQ_ENTITY_CONTRACTS_DIR "${HQ_CONTRACTS_DIR}/entities")
set(HQ_MQTT_CONTRACT "${HQ_CONTRACTS_DIR}/mqtt.asyncapi.yaml")
set(HQ_DEVICE_SCHEMA "${HQ_DEVICE_CONTRACTS_DIR}/schema.json")
set(HQ_ENTITY_SCHEMA "${HQ_ENTITY_CONTRACTS_DIR}/schema.json")

set(HQ_CODEGEN_TOOL_DIR "${HQ_REPO_ROOT}/tools/codegen")
# Every module of the generator is a dependency of the generated header: an
# edit to the renderer regenerates the header exactly like an edit to the
# contract does.
set(HQ_CODEGEN_SOURCES
  "${HQ_CODEGEN_TOOL_DIR}/generate.py"
  "${HQ_CODEGEN_TOOL_DIR}/contract.py"
  "${HQ_CODEGEN_TOOL_DIR}/entity_type.py"
  "${HQ_CODEGEN_TOOL_DIR}/asyncapi.py"
  "${HQ_CODEGEN_TOOL_DIR}/cheader.py"
  "${HQ_CODEGEN_TOOL_DIR}/catalog.py"
  "${HQ_CODEGEN_TOOL_DIR}/canopen_map.py"
  "${HQ_CODEGEN_TOOL_DIR}/canopen_od.py"
  "${HQ_CODEGEN_TOOL_DIR}/gateway_table.py"
)

# hq_codegen_require_python()
#
# Fails at configure time when the tooling interpreter cannot import the modules
# the generator needs (PyYAML for the contracts, jsonschema for the schema
# validation). A missing dependency must surface as a configuration error with
# the command that fixes it, never as a build failure of a target that happens
# to be built first.
function(hq_codegen_require_python)
  if(NOT DEFINED HQ_PYTHON_EXECUTABLE OR HQ_PYTHON_EXECUTABLE STREQUAL "")
    message(FATAL_ERROR
      "HQ_PYTHON_EXECUTABLE is not set. Include cmake/configure.cmake before "
      "cmake/codegen.cmake.")
  endif()

  foreach(_hq_module IN ITEMS yaml jsonschema)
    execute_process(
      COMMAND "${HQ_PYTHON_EXECUTABLE}" -c "import ${_hq_module}"
      RESULT_VARIABLE _hq_codegen_import_result
      OUTPUT_QUIET
      ERROR_QUIET
    )
    if(NOT _hq_codegen_import_result EQUAL 0)
      message(FATAL_ERROR
        "The Python interpreter '${HQ_PYTHON_EXECUTABLE}' cannot import "
        "'${_hq_module}', which tools/codegen needs to validate the contracts "
        "in ${HQ_CONTRACTS_DIR}.\n"
        "Install the tooling dependencies with:\n"
        "  ${HQ_PYTHON_EXECUTABLE} -m pip install pyyaml jsonschema")
    endif()
  endforeach()
  unset(_hq_module)
  unset(_hq_codegen_import_result)
endfunction()

# hq_codegen_contract_header(<device.yaml> <output variable>)
#
# Adds a build-time rule that generates the C header of one device contract and
# returns its path in <output variable>. The header name follows the contract
# identifier (contracts/devices/<id>.yaml -> hq_contract_<id>.h), which the
# generator enforces.
function(hq_codegen_contract_header device output)
  get_filename_component(_hq_device "${device}" ABSOLUTE)
  get_filename_component(_hq_id "${_hq_device}" NAME_WE)
  set(_hq_header "${HQ_CODEGEN_OUT_DIR}/hq_contract_${_hq_id}.h")
  file(GLOB _hq_entity_documents CONFIGURE_DEPENDS
       "${HQ_ENTITY_CONTRACTS_DIR}/*.yaml")

  add_custom_command(
    OUTPUT "${_hq_header}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${HQ_CODEGEN_OUT_DIR}"
    COMMAND "${HQ_PYTHON_EXECUTABLE}" "${HQ_CODEGEN_TOOL_DIR}/generate.py"
            "${_hq_device}"
            --out "${HQ_CODEGEN_OUT_DIR}"
            --asyncapi "${HQ_MQTT_CONTRACT}"
            --entities-dir "${HQ_ENTITY_CONTRACTS_DIR}"
    DEPENDS "${_hq_device}" "${HQ_MQTT_CONTRACT}" "${HQ_DEVICE_SCHEMA}"
            "${HQ_ENTITY_SCHEMA}" ${_hq_entity_documents}
            ${HQ_CODEGEN_SOURCES}
    COMMENT "Generating contract header hq_contract_${_hq_id}.h"
    VERBATIM
  )

  set(${output} "${_hq_header}" PARENT_SCOPE)
endfunction()

# hq_codegen_canopen_od(<device.yaml> <output variable> [extra COB-ID ...])
#
# Generates OD.c, OD.h and hq_contract_<id>_canopen.h in
# ${HQ_CODEGEN_OUT_DIR}/canopen_<device-id>. The output variable contains all
# three paths for use as target sources; add that subdirectory to the target's
# include directories. Extra arguments are COB-ID bases for TPDO5 onwards. The
# generated node ID defaults to 1.
function(hq_codegen_canopen_od device output)
  get_filename_component(_hq_device "${device}" ABSOLUTE)
  get_filename_component(_hq_id "${_hq_device}" NAME_WE)
  set(_hq_od_dir "${HQ_CODEGEN_OUT_DIR}/canopen_${_hq_id}")
  set(_hq_od_c "${_hq_od_dir}/OD.c")
  set(_hq_od_h "${_hq_od_dir}/OD.h")
  set(_hq_index_header "${_hq_od_dir}/hq_contract_${_hq_id}_canopen.h")
  set(_hq_cob_id_args)
  foreach(_hq_cob_id IN LISTS ARGN)
    list(APPEND _hq_cob_id_args --canopen-extra-cob-id "${_hq_cob_id}")
  endforeach()
  file(GLOB _hq_entity_documents CONFIGURE_DEPENDS
       "${HQ_ENTITY_CONTRACTS_DIR}/*.yaml")

  add_custom_command(
    OUTPUT "${_hq_od_c}" "${_hq_od_h}" "${_hq_index_header}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${HQ_CODEGEN_OUT_DIR}"
    COMMAND "${HQ_PYTHON_EXECUTABLE}" "${HQ_CODEGEN_TOOL_DIR}/generate.py"
            "${_hq_device}"
            --canopen-od "${_hq_od_dir}"
            --entities-dir "${HQ_ENTITY_CONTRACTS_DIR}"
            ${_hq_cob_id_args}
    DEPENDS "${_hq_device}" "${HQ_DEVICE_SCHEMA}"
            "${HQ_ENTITY_SCHEMA}" ${_hq_entity_documents}
            ${HQ_CODEGEN_SOURCES}
    COMMENT "Generating CANopen object dictionary for ${_hq_id}"
    VERBATIM
  )

  set(${output} "${_hq_od_c};${_hq_od_h};${_hq_index_header}" PARENT_SCOPE)
endfunction()
