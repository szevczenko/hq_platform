# src/CMakeLists.txt — host/POSIX component tree
#
# The component list is NOT repeated here. It is declared once in
# cmake/hq_components.cmake, where every component is registered only when its
# Kconfig symbol is enabled in the generated configuration. Including that file
# adds the enabled components as subdirectories and skips the disabled ones
# entirely, so this file stays independent of the number and names of the
# components.
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/hq_components.cmake)
