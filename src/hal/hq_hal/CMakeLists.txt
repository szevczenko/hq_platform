# src/hal/hq_hal/CMakeLists.txt — HAL build description (host and ESP-IDF)
#
# Collision-free naming: ESP-IDF derives an external component's name from the
# basename of its component directory.  The HAL therefore lives in
# src/hal/hq_hal/, whose basename supplies the collision-free component name
# `hq_hal`; a directory named `hal` would override the framework `hal`
# component shipped with ESP-IDF.  This file is the single source of truth:
# one source list, one include list and exactly one registration call.
#
# Platform branches:
#   - host/POSIX branch: `hq_hal` is a STATIC library that compiles exactly
#     the POSIX GPIO and PWM backend sources (src/hal/hq_hal/posix/*.c) and exports
#     src/hal/hq_hal/include publicly.  The POSIX backend directory is exposed only
#     privately (it contains the host/test-only inspection header
#     hal_posix_inspect.h, which must never become part of the public
#     interface); tests reach it directly through their own include path.
#   - ESP-IDF branch: `hq_hal` component compiling the ESP-IDF GPIO backend
#     (src/hal/hq_hal/esp/hal_gpio_esp.c) and the ESP-IDF PWM backend
#     (src/hal/hq_hal/esp/hal_pwm_esp.c), and exporting src/hal/hq_hal/include
#     publicly.  It intentionally does not reference any POSIX source or
#     header; the ESP-IDF `driver` dependency (GPIO and LEDC) is an
#     implementation-private dependency.
# Only the public include directory is ever exposed publicly, so host builds
# never parse ESP-IDF headers and the ESP-IDF public interface never exposes
# POSIX implementation headers.

set(HAL_PUBLIC_INCLUDES
  ${CMAKE_CURRENT_LIST_DIR}/include
)

if(ESP_PLATFORM)
  # ESP-IDF branch.  The component name comes from the hq_hal/ directory
  # basename.  The component compiles exactly the ESP-IDF
  # GPIO backend (src/hal/hq_hal/esp/hal_gpio_esp.c) and the ESP-IDF PWM backend
  # (src/hal/hq_hal/esp/hal_pwm_esp.c) and exports only the public
  # include directory; it never compiles any POSIX source.  The dependency
  # on the ESP-IDF `driver` component (GPIO + LEDC) is implementation-private
  # (PRIV_REQUIRES): it is required to compile the backend sources but must
  # never leak into the public interface, which stays pure C99.
  #
  # CAN (hal_can.h): with CONFIG_HQ_HAL_CAN the dispatcher and the on-chip TWAI
  # backend are compiled and the component additionally needs
  # `esp_driver_twai` (the controller) and `hq_osal` (receive queue, locks) -
  # both private. ESP-IDF evaluates this file twice, the first time before the
  # Kconfig variables exist (requirements expansion), so the generated
  # fragment is read here exactly as hq_net does.
  set(HAL_ESP_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/esp/hal_gpio_esp.c
    ${CMAKE_CURRENT_LIST_DIR}/esp/hal_pwm_esp.c
  )
  set(HAL_ESP_PRIV_REQUIRES driver)
  set(HAL_ESP_PRIV_INCLUDES "")
  if(NOT DEFINED CONFIG_HQ_HAL_CAN AND DEFINED ENV{HQ_CONFIG_CMAKE})
    include("$ENV{HQ_CONFIG_CMAKE}")
  endif()
  if(CONFIG_HQ_HAL_CAN)
    list(APPEND HAL_ESP_SOURCES
      ${CMAKE_CURRENT_LIST_DIR}/esp/hal_can_esp.c
      ${CMAKE_CURRENT_LIST_DIR}/esp/hal_can_twai.c
    )
    list(APPEND HAL_ESP_PRIV_REQUIRES esp_driver_twai hq_osal)
    list(APPEND HAL_ESP_PRIV_INCLUDES ${HQ_CONFIG_DIR})
  endif()
  idf_component_register(
    SRCS ${HAL_ESP_SOURCES}
    INCLUDE_DIRS ${HAL_PUBLIC_INCLUDES}
    PRIV_INCLUDE_DIRS ${HAL_ESP_PRIV_INCLUDES}
    PRIV_REQUIRES ${HAL_ESP_PRIV_REQUIRES}
  )
else()
  # Host/POSIX branch.  `hq_hal` is a STATIC library that compiles exactly the
  # POSIX GPIO and PWM backend sources (no other HAL source is included) and
  # exports only the public include directory.  The POSIX backend directory is
  # kept PRIVATE: it provides the host/test-only inspection header
  # (hal_posix_inspect.h) used by the backend sources and by unit tests, and
  # must not leak into the public interface.
  set(HAL_POSIX_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/posix/hal_gpio_posix.c
    ${CMAKE_CURRENT_LIST_DIR}/posix/hal_pwm_posix.c
  )
  # CAN (hal_can.h): SocketCAN backend plus the in-process virtual bus.
  if(CONFIG_HQ_HAL_CAN)
    list(APPEND HAL_POSIX_SOURCES
      ${CMAKE_CURRENT_LIST_DIR}/posix/hal_can_posix.c
      ${CMAKE_CURRENT_LIST_DIR}/posix/hal_can_loopback.c
      ${CMAKE_CURRENT_LIST_DIR}/posix/hal_can_socketcan.c
    )
  endif()
  add_library(hq_hal STATIC ${HAL_POSIX_SOURCES})
  target_include_directories(hq_hal
    PUBLIC ${HAL_PUBLIC_INCLUDES}
    PRIVATE ${CMAKE_CURRENT_LIST_DIR}/posix
  )
  if(CONFIG_HQ_HAL_CAN)
    find_package(Threads REQUIRED)
    target_link_libraries(hq_hal PRIVATE Threads::Threads)
  endif()
endif()
