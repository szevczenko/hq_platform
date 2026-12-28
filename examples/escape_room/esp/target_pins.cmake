# The TWAI driver takes its pins from hq_config.h, which is generated from the
# project defconfig and does not see sdkconfig.defaults.<target>. Configure
# from a copy of the defconfig that carries the pins of the target instead.

# Sets <defconfig_var> to that copy, written into the build directory. Without
# a sdkconfig.defaults.<IDF_TARGET> naming TWAI pins it is left unchanged.
function(er_apply_target_pins defconfig_var)
  set(target_defaults
    "${CMAKE_CURRENT_SOURCE_DIR}/sdkconfig.defaults.${IDF_TARGET}")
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
