# The TWAI driver takes its pins from hq_config.h, which is generated from the
# project defconfig and does not see sdkconfig.defaults.<target>. Configure
# from a copy of the defconfig that carries the pins of the target instead.

set(ER_ESP_PROJECTS_DIR "${CMAKE_CURRENT_LIST_DIR}")

# Sets <defconfig_var> to that copy, written into the build directory. The pins
# come from sdkconfig.defaults.<IDF_TARGET> of the current project, or of the
# directory given as the second argument; without such a file naming TWAI pins
# the variable is left unchanged.
function(er_apply_target_pins defconfig_var)
  set(project_dir "${CMAKE_CURRENT_SOURCE_DIR}")
  if(ARGC GREATER 1)
    set(project_dir "${ARGV1}")
  endif()
  set(target_defaults "${project_dir}/sdkconfig.defaults.${IDF_TARGET}")
  if(NOT EXISTS "${target_defaults}")
    return()
  endif()
  set(pin_regex "CONFIG_HQ_HAL_CAN_TWAI_[RT]X_GPIO=[0-9]+")
  file(STRINGS "${target_defaults}" pins REGEX "^${pin_regex}$")
  if(NOT pins)
    return()
  endif()

  set(defconfig "${${defconfig_var}}")
  file(READ "${defconfig}" content)
  string(REGEX REPLACE "${pin_regex}\n?" "" content "${content}")
  list(JOIN pins "\n" pins)
  get_filename_component(name "${defconfig}" NAME)
  set(generated "${CMAKE_CURRENT_BINARY_DIR}/${name}")
  file(WRITE "${generated}" "${content}\n${pins}\n")
  if(NOT CMAKE_SCRIPT_MODE_FILE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${defconfig}" "${target_defaults}")
  endif()
  set(${defconfig_var} "${generated}" PARENT_SCOPE)
endfunction()

# For the root ESP-IDF project: a root escape-room CAN profile takes the pins of
# the project it belongs to. Other profiles are left unchanged.
function(er_apply_root_target_pins defconfig_var)
  get_filename_component(name "${${defconfig_var}}" NAME)
  if(name MATCHES "^escape_room_(node|gateway)_esp\\.defconfig$")
    er_apply_target_pins(${defconfig_var}
      "${ER_ESP_PROJECTS_DIR}/${CMAKE_MATCH_1}")
    set(${defconfig_var} "${${defconfig_var}}" PARENT_SCOPE)
  endif()
endfunction()
