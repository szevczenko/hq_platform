if(NOT ESP_PLATFORM)
  include(${CMAKE_CURRENT_SOURCE_DIR}/common_tests.cmake)
  add_subdirectory(app_services)

  if(CONFIG_HQ_INPUT)
    add_executable(hq_level_input_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_input/hq_level_input_test.c
      ${CMAKE_CURRENT_SOURCE_DIR}/../src/io/hq_input/hq_level_input.c
    )
    target_include_directories(hq_level_input_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/io/hq_input/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/include
    )
    target_compile_options(hq_level_input_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(hq_level_input_tests unity)
    add_test(NAME hq_level_input_tests COMMAND hq_level_input_tests)
    set_tests_properties(hq_level_input_tests PROPERTIES LABELS "unit;io;input")
  endif()

  if(CONFIG_HQ_OUTPUT)
    add_executable(hq_output_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_output/hq_output_test.c
    )
    target_include_directories(hq_output_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/posix
    )
    target_compile_options(hq_output_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(hq_output_tests hq_output hq_hal unity)
    add_test(NAME hq_output_tests COMMAND hq_output_tests)
    set_tests_properties(hq_output_tests PROPERTIES LABELS "unit;io;output")
  endif()

  # ---- hq_liveness domain logic tests ----
  # The component is pure logic: the tests inject a fake clock and a fake
  # manual-mode store, so timeout, heartbeat refresh, manual mode, restart
  # restore and 32-bit wrap-around are verified without real time.
  if(CONFIG_HQ_LIVENESS)
    add_executable(hq_liveness_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_liveness/hq_liveness_test.c
    )

    target_compile_options(hq_liveness_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_liveness_tests
      hq_liveness
      unity
    )

    add_test(NAME hq_liveness_tests COMMAND hq_liveness_tests)
    set_tests_properties(hq_liveness_tests PROPERTIES LABELS "unit;domain;liveness")

    message(STATUS "Tests: Building hq_liveness domain test application (hq_liveness_tests)")
  endif()

  # ---- hq_entity domain logic tests ----
  if(CONFIG_HQ_ENTITY)
    add_executable(hq_entity_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity/hq_entity_test.c
    )

    target_compile_options(hq_entity_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_entity_tests
      hq_entity
      unity
    )

    add_test(NAME hq_entity_tests COMMAND hq_entity_tests)
    set_tests_properties(hq_entity_tests PROPERTIES LABELS "unit;domain;entity")

    message(STATUS "Tests: Building hq_entity domain test application (hq_entity_tests)")
  endif()

  if(CONFIG_HQ_ENTITY_BLOCKS)
    add_executable(hq_entity_blocks_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity_blocks/hq_entity_blocks_test.c
    )

    target_compile_options(hq_entity_blocks_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(hq_entity_blocks_tests
      hq_entity_blocks
      unity
    )

    add_test(NAME hq_entity_blocks_tests COMMAND hq_entity_blocks_tests)
    set_tests_properties(hq_entity_blocks_tests PROPERTIES LABELS "unit;domain;entity")

    message(STATUS "Tests: Building hq_entity_blocks domain test application (hq_entity_blocks_tests)")
  endif()

  if(CONFIG_HQ_ENTITY_MQTT)
    add_executable(hq_entity_mqtt_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity_mqtt/hq_entity_mqtt_test.c
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity_mqtt/integration_stub.c
    )
    target_include_directories(hq_entity_mqtt_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity_mqtt
              ${HQ_CJSON_INCLUDE_DIRS}
              ${HQ_CONFIG_DIR}
    )
    target_compile_options(hq_entity_mqtt_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(hq_entity_mqtt_tests
      hq_entity_mqtt
      hq_cjson
      unity
    )
    add_test(NAME hq_entity_mqtt_tests COMMAND hq_entity_mqtt_tests)
    set_tests_properties(hq_entity_mqtt_tests PROPERTIES
      LABELS "unit;integrations;entity")

    message(STATUS "Tests: Building hq_entity_mqtt adapter test application (hq_entity_mqtt_tests)")
  endif()

  if(CONFIG_HQ_ENTITY_CANOPEN AND HQ_BUILD_TESTS)
    include(${HQ_REPO_ROOT}/cmake/codegen.cmake)
    hq_codegen_require_python()
    set(HQ_ENTITY_CANOPEN_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/hq_entity_canopen)
    set(HQ_ENTITY_CANOPEN_TEST_CONTRACT
      ${HQ_ENTITY_CANOPEN_TEST_DIR}/hq_entity_canopen_test.yaml)
    hq_codegen_contract_header(
      ${HQ_ENTITY_CANOPEN_TEST_CONTRACT}
      HQ_ENTITY_CANOPEN_TEST_CONTRACT_HEADER)
    hq_codegen_canopen_od(
      ${HQ_ENTITY_CANOPEN_TEST_CONTRACT}
      HQ_ENTITY_CANOPEN_TEST_OD_SOURCES)

    add_library(hq_entity_canopen_test_stack STATIC
      ${HQ_CANOPEN_NODE_SOURCE}
      ${HQ_ENTITY_CANOPEN_TEST_OD_SOURCES})
    target_include_directories(hq_entity_canopen_test_stack
      PUBLIC ${HQ_CODEGEN_OUT_DIR}/canopen_hq_entity_canopen_test)
    target_link_libraries(hq_entity_canopen_test_stack PUBLIC hq_canopen)

    add_executable(hq_entity_canopen_tests
      ${HQ_ENTITY_CANOPEN_TEST_DIR}/hq_entity_canopen_test.c
      ${HQ_ENTITY_CANOPEN_TEST_CONTRACT_HEADER})
    target_include_directories(hq_entity_canopen_tests
      PRIVATE ${HQ_CODEGEN_OUT_DIR}
              ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/posix)
    target_compile_options(hq_entity_canopen_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(hq_entity_canopen_tests
      hq_entity_canopen
      hq_entity_canopen_test_stack
      hq_entity
      hq_can
      hq_hal
      hq_osal
      unity
      pthread)
    add_test(NAME hq_entity_canopen_tests COMMAND hq_entity_canopen_tests)
    set_tests_properties(hq_entity_canopen_tests PROPERTIES
      LABELS "unit;integrations;entity;canopen" TIMEOUT 60)

    message(STATUS "Tests: Building hq_entity_canopen virtual-bus test application")
  endif()

  # ---- hq_puzzle domain logic tests ----
  # The component is pure logic as well: the tests drive the vtable with a
  # recording ops table, the persistent configuration with an in-memory store
  # and the sample puzzle with a scripted digital input, so the state machine
  # (allowed and disallowed transitions), the compile-time puzzle list and the
  # startup configuration loading are verified without I/O and without time.
  if(CONFIG_HQ_PUZZLE)
    add_executable(hq_puzzle_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_puzzle/hq_puzzle_test.c
    )

    target_compile_options(hq_puzzle_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_puzzle_tests
      hq_puzzle
      unity
    )

    add_test(NAME hq_puzzle_tests COMMAND hq_puzzle_tests)
    set_tests_properties(hq_puzzle_tests PROPERTIES LABELS "unit;domain;puzzle")

    message(STATUS "Tests: Building hq_puzzle domain test application (hq_puzzle_tests)")
  endif()

  # Optional focused sanitizer build for the race regression executable and,
  # with "address", for the domain components and their tests (see the end of
  # this file).  Accepted values: ""/none (default), "address" (ASan + UBSan),
  # "thread" (clang TSan data-race detector where supported).
  set(HQ_SANITIZE "" CACHE STRING "Focused sanitizer for race and domain tests: none|address|thread")

  # Optional directory containing the sanitizer runtime shared libraries that
  # belongs with the active toolchain (libasan.so, libubsan.so, libtsan.so and
  # their versioned SONAME links).  Some toolchains split the sanitizer runtime
  # out of the base compiler into a separate package (Fedora: libasan, libubsan,
  # libtsan); when that package is missing the compiler's own linker scripts
  # point at absent system files and the focused build cannot link.  Pointing
  # this at a user-local copy of the matching runtime lets the focused sanitizer
  # build link and run on such hosts.  The raced executables must then be run
  # with LD_LIBRARY_PATH set to this directory so the loader finds the SONAME
  # (e.g. libasan.so.8) at run time.
  set(HQ_SANITIZE_RUNTIME_DIR "" CACHE STRING
      "Optional dir with sanitizer runtime libs (libasan.so, libubsan.so, libtsan.so + SONAME links)")

  # ---- HAL public API contract tests ----
  # Header-only contract test.  The public HAL API is the normative contract
  # for the GPIO/PWM backends, which do not exist yet,
  # so this target compiles the public headers standalone on the host
  # (proving they are self-contained, valid C and free of target-specific
  # includes) and validates the documented portable types and constants.
  add_executable(hal_api_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/hal/hal_api_test.c
  )

  target_include_directories(hal_api_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/include
  )

  target_compile_options(hal_api_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)

  target_link_libraries(hal_api_tests
    unity
  )

  add_test(NAME hal_api_tests COMMAND hal_api_tests)
  set_tests_properties(hal_api_tests PROPERTIES LABELS "unit;hal")

  message(STATUS "Tests: Building HAL API contract test (hal_api_tests)")

  # ---- HAL POSIX backend tests ----
  # Exercises the real POSIX GPIO/PWM backends (src/hal/posix) against the
  # portable contract: argument/pin validation, the non-idempotent
  # init/write/read/deinit lifecycle, logical-value round trips for both
  # active polarities, and PWM duty-cycle range checks (including NaN/inf).
  # hq_hal is the STATIC host library that compiles the
  # POSIX backend sources; linking it verifies that the host library is
  # discovered by the POSIX build, exports src/hal/include as its public
  # include directory, and provides the portable GPIO/PWM symbols.  The POSIX
  # backend directory is exposed directly to tests so the host-only inspection
  # API (hal_posix_inspect.h) can be used to verify backend state.
  add_executable(hal_posix_backend_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/hal/hal_posix_backend_test.c
  )

  target_include_directories(hal_posix_backend_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/posix
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_link_libraries(hal_posix_backend_tests
    hq_hal
    unity
  )

  add_test(NAME hal_posix_backend_tests COMMAND hal_posix_backend_tests)
  set_tests_properties(hal_posix_backend_tests PROPERTIES LABELS "unit;hal")

  message(STATUS "Tests: Building HAL POSIX backend test (hal_posix_backend_tests)")

  # ---- CAN HAL (hal_can.h) ----
  # hal_can_tests: the API contract on the in-process virtual bus; needs no
  # kernel support and no hardware.
  # hal_can_socketcan_tests: the same API on a Linux SocketCAN interface
  # (vcan0 by default, HQ_TEST_CAN_IFACE overrides). It exits 77 (CTest:
  # skipped) with a clear message when the interface does not exist.
  if(CONFIG_HQ_HAL_CAN)
    find_package(Threads REQUIRED)

    foreach(can_test hal_can_tests hal_can_socketcan_tests)
      if(can_test STREQUAL "hal_can_tests")
        set(can_source ${CMAKE_CURRENT_SOURCE_DIR}/hal/hal_can_test.c)
      else()
        set(can_source ${CMAKE_CURRENT_SOURCE_DIR}/hal/hal_can_socketcan_test.c)
      endif()
      add_executable(${can_test} ${can_source})
      target_include_directories(${can_test}
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/include
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/posix
        PRIVATE ${HQ_CONFIG_DIR}
      )
      target_compile_options(${can_test} PRIVATE -Wall -Wextra -Werror -Wpedantic)
      target_link_libraries(${can_test} hq_hal unity Threads::Threads)
      add_test(NAME ${can_test} COMMAND ${can_test})
      set_tests_properties(${can_test} PROPERTIES LABELS "unit;hal;can")
    endforeach()
    set_tests_properties(hal_can_socketcan_tests PROPERTIES SKIP_RETURN_CODE 77)

    message(STATUS "Tests: Building CAN HAL tests (hal_can_tests, hal_can_socketcan_tests)")
  endif()

  # ---- hq_can service tests ----
  # Two hq_can instances on the in-process virtual CAN bus (no kernel support,
  # no hardware): lifecycle, dispatch by identifier and mask, serialised
  # transmit, bus-off recovery policy, several buses.
  if(CONFIG_HQ_CAN)
    find_package(Threads REQUIRED)
    add_executable(hq_can_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/fieldbus/hq_can_test.c
    )
    target_include_directories(hq_can_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/posix
      PRIVATE ${HQ_CONFIG_DIR}
    )
    target_compile_options(hq_can_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(hq_can_tests hq_can hq_hal hq_osal unity Threads::Threads)
    add_test(NAME hq_can_tests COMMAND hq_can_tests)
    set_tests_properties(hq_can_tests PROPERTIES LABELS "unit;fieldbus;can")

    message(STATUS "Tests: Building hq_can service tests (hq_can_tests)")
  endif()

  # ---- hq_j1939 tests ----
  # Two J1939 nodes on the in-process virtual CAN bus with a fake protocol
  # clock: address claim and contention, single-frame and multi-packet
  # transfers, protocol timeouts.
  if(CONFIG_HQ_J1939)
    find_package(Threads REQUIRED)
    add_executable(hq_j1939_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/j1939/hq_j1939_test.c
    )
    target_include_directories(hq_j1939_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/posix
      PRIVATE ${HQ_CONFIG_DIR}
    )
    target_compile_options(hq_j1939_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
    target_link_libraries(hq_j1939_tests hq_j1939 hq_can hq_hal hq_osal unity Threads::Threads)
    add_test(NAME hq_j1939_tests COMMAND hq_j1939_tests)
    set_tests_properties(hq_j1939_tests PROPERTIES LABELS "unit;fieldbus;j1939" TIMEOUT 120)

    message(STATUS "Tests: Building hq_j1939 tests (hq_j1939_tests)")
  endif()

  # ---- HAL API contract host unit tests ----
  # Host unit tests validating the portable HAL contract against the real
  # POSIX GPIO/PWM backends.  Like hal_posix_backend_tests they link the
  # static host library `hq_hal` and reach into the POSIX backend directory
  # for the host/test-only inspection helpers (hal_posix_inspect.h) so the
  # raw electrical polarity behavior (the truth table) can be asserted
  # directly.  They run entirely on the host and need neither ESP-IDF nor
  # physical ESP hardware.
  add_executable(test_hal
    ${CMAKE_CURRENT_SOURCE_DIR}/test_hal.c
  )

  target_include_directories(test_hal
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/posix
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_compile_options(test_hal PRIVATE -Wall -Wextra -Werror -Wpedantic)

  target_link_libraries(test_hal
    hq_hal
    unity
  )

  add_test(NAME test_hal COMMAND test_hal)
  set_tests_properties(test_hal PROPERTIES LABELS "unit;hal")

  message(STATUS "Tests: Building HAL API contract host test (test_hal)")

  # ---- HAL ESP PWM backend tests against an LEDC driver test double ----
  # Compiles the real ESP-IDF PWM backend (src/hal/esp/hal_pwm_esp.c) on the
  # host against a test double of the legacy LEDC/GPIO driver surface
  # (tests/hal_esp/mock + ledc_mock.c) so the runtime contract of the backend
  # can be verified without ESP hardware.  The same test is built four
  # times with different simulated ESP-IDF versions (5.0, 5.1, 5.3 and 5.5),
  # proving that the version guards around
  # ledc_timer_config_t.deconfigure (ESP-IDF >= 5.2) and
  # ledc_channel_config_t.sleep_mode (ESP-IDF >= 5.4) compile for every
  # supported release line, and that the backend never becomes part of the
  # host `hq_hal` target (it is compiled directly into these test binaries).
  set(HAL_ESP_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/hal_esp)
  set(HAL_ESP_MOCK_DIR ${HAL_ESP_TEST_DIR}/mock)

  foreach(idf_version IN ITEMS "5.0" "5.1" "5.3" "5.5")
    string(REPLACE "." ";" idf_version_parts "${idf_version}")
    list(GET idf_version_parts 0 idf_major)
    list(GET idf_version_parts 1 idf_minor)
    set(test_name "hal_pwm_esp_tests_idf${idf_major}${idf_minor}")

    add_executable(${test_name}
      ${HAL_ESP_TEST_DIR}/hal_pwm_esp_test.c
      ${HAL_ESP_TEST_DIR}/ledc_mock.c
      ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/esp/hal_pwm_esp.c
    )

    target_include_directories(${test_name}
      PRIVATE ${HAL_ESP_MOCK_DIR}
      PRIVATE ${HAL_ESP_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/include
      PRIVATE ${HQ_CONFIG_DIR}
    )

    target_compile_definitions(${test_name} PRIVATE
      HAL_PWM_MOCK_IDF_MAJOR=${idf_major}
      HAL_PWM_MOCK_IDF_MINOR=${idf_minor}
    )

    target_compile_options(${test_name} PRIVATE -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(${test_name}
      unity
    )

    add_test(NAME ${test_name} COMMAND ${test_name})
    set_tests_properties(${test_name} PROPERTIES LABELS "unit;hal")

    message(STATUS "Tests: Building HAL ESP PWM backend test (${test_name}, IDF ${idf_major}.${idf_minor})")
  endforeach()

  # ---- CAN HAL on the ESP-IDF TWAI backend, against a driver test double ----
  # Compiles the real dispatcher (hal_can_esp.c) and TWAI backend
  # (hal_can_twai.c) on the host. esp_driver_twai is replaced by
  # tests/hal_esp/twai_mock.c (+ mock/esp_twai*.h) and the OSAL queue/mutex by
  # osal_mock.c, so the translation of hal_can_config_t into the driver
  # configuration, the transmit pool, the ISR-to-queue bridge and the error
  # mapping are verified without hardware.
  find_package(Threads REQUIRED)
  add_executable(hal_can_twai_tests
    ${HAL_ESP_TEST_DIR}/hal_can_twai_test.c
    ${HAL_ESP_TEST_DIR}/twai_mock.c
    ${HAL_ESP_TEST_DIR}/osal_mock.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/esp/hal_can_esp.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/esp/hal_can_twai.c
  )
  target_include_directories(hal_can_twai_tests
    PRIVATE ${HAL_ESP_MOCK_DIR}
    PRIVATE ${HAL_ESP_TEST_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/hal/hq_hal/esp
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    PRIVATE ${HQ_CONFIG_DIR}
  )
  # No -Wpedantic: the esp_driver_twai headers (mirrored by the mock) use
  # anonymous structs, which ESP-IDF builds as GNU C.
  target_compile_options(hal_can_twai_tests PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(hal_can_twai_tests unity Threads::Threads)
  add_test(NAME hal_can_twai_tests COMMAND hal_can_twai_tests)
  set_tests_properties(hal_can_twai_tests PROPERTIES LABELS "unit;hal;can")
  message(STATUS "Tests: Building CAN HAL TWAI backend test (hal_can_twai_tests)")

  # POSIX platform: unified test application
  add_executable(osal_tests
    ${HQ_COMMON_TEST_RUNNER}
    ${HQ_COMMON_OSAL_TEST_SOURCES}
  )

  target_include_directories(osal_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(osal_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    )
  elseif(CONFIG_HQ_PLATFORM_ESP)
    target_include_directories(osal_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/esp
    )
  endif()

  target_compile_definitions(osal_tests PRIVATE OSAL_TESTS_AGGREGATE)

  target_link_libraries(osal_tests
    hq_osal
    unity
    pthread
  )

  add_test(NAME osal_tests COMMAND osal_tests)
  set_tests_properties(osal_tests PROPERTIES LABELS "unit;osal")

  message(STATUS "Tests: Building unified test application (osal_tests)")

  # ---- ESP OSAL timer backend lifetime test ----
  # Compiles the real ESP-IDF timer backend (src/core/hq_osal/esp/osal_timer_impl.c)
  # and the shared metadata lifetime protocol it sits on
  # (src/core/hq_osal/common/osal_timer_meta.c) on the host against a FreeRTOS
  # timer test double whose xTimerDelete() only queues deletion: a callback the
  # service task still runs after osal_timer_delete() must not dispatch, and a
  # slot the pool handed to a new timer must never be dispatched through a
  # stale handle of the deleted timer.
  add_executable(osal_timer_esp_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/osal/esp/osal_timer_esp_test.c
    ${CMAKE_CURRENT_SOURCE_DIR}/osal/esp/freertos_timer_mock.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/esp/osal_timer_impl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/common/osal_timer_meta.c
  )

  target_include_directories(osal_timer_esp_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/osal/esp/mock
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/osal/esp
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/esp
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/common
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_compile_options(osal_timer_esp_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)

  target_link_libraries(osal_timer_esp_tests
    unity
    pthread
  )

  add_test(NAME osal_timer_esp_tests COMMAND osal_timer_esp_tests)
  set_tests_properties(osal_timer_esp_tests PROPERTIES LABELS "unit;osal")

  message(STATUS "Tests: Building ESP OSAL timer backend lifetime test (osal_timer_esp_tests)")

  # ---- OSAL timer metadata lifetime test (delete versus expiry) ----
  # Drives the metadata admission/retirement protocol on its own, with the
  # timer service task of the ESP backend stood in for by test threads: one
  # thread pauses callback admission, another deletes the timer while it is
  # paused, and the admission is then let resume. Covers the interleaving the
  # ESP backend cannot be preempted into on the host, plus the slot states a
  # delete walks through (retired but not acknowledged, acknowledged with a
  # callback still running, reused by the next timer).
  add_executable(osal_timer_meta_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/osal/meta/osal_timer_meta_test.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/common/osal_timer_meta.c
  )

  target_include_directories(osal_timer_meta_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/common
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_compile_options(osal_timer_meta_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)

  target_link_libraries(osal_timer_meta_tests
    unity
    pthread
  )

  add_test(NAME osal_timer_meta_tests COMMAND osal_timer_meta_tests)
  set_tests_properties(osal_timer_meta_tests PROPERTIES LABELS "unit;osal" TIMEOUT 60)

  message(STATUS "Tests: Building OSAL timer metadata lifetime test (osal_timer_meta_tests)")

  # ---- HTTP OTA transport tests ----
  # Built only when the optional hq_ota_http component is enabled (it requires
  # both OSAL and Mongoose). Drives the real transport against a loopback HTTP
  # server and the real OSAL POSIX OTA slot: checksum gating, size bounding,
  # truncated transfers, HTTP error answers, refused connections and argument
  # validation.
  if(CONFIG_HQ_OTA_HTTP)
    add_executable(hq_ota_http_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_ota_http/hq_ota_http_test.c
    )

    target_include_directories(hq_ota_http_tests
      PRIVATE ${HQ_CONFIG_DIR}
    )

    target_link_libraries(hq_ota_http_tests
      hq_ota_http
      hq_osal
      hq_mongoose
      unity
      pthread
    )

    add_test(NAME hq_ota_http_tests COMMAND hq_ota_http_tests)
    set_tests_properties(hq_ota_http_tests PROPERTIES LABELS "unit;hq_ota_http")

    message(STATUS "Tests: Building HTTP OTA transport test application (hq_ota_http_tests)")
  endif()

  # ---- Network service public API contract test ----
  # Includes only hq_net.h, proving the generic service API needs no
  # backend-specific header. The test follows the HQ_NET gate, so a no-network
  # profile builds no network test binary.
  if(CONFIG_HQ_NET)
    add_executable(hq_net_api_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/hq_net/hq_net_api_test.c
    )

    target_include_directories(hq_net_api_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_net/include
      PRIVATE ${HQ_CONFIG_DIR}
    )

    target_compile_options(hq_net_api_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_net_api_tests
      hq_net
      unity
      pthread
    )

    add_test(NAME hq_net_api_tests COMMAND hq_net_api_tests)
    set_tests_properties(hq_net_api_tests PROPERTIES LABELS "unit;hq_net")

    message(STATUS "Tests: Building network service API test (hq_net_api_tests)")
  endif() # CONFIG_HQ_NET

  # ---- Wi-Fi tests (uses mock HAL instead of platform HAL) ----
  # The Wi-Fi component is optional: its tests follow the same Kconfig gate as
  # the component itself, so a configuration without HQ_WIFI builds no Wi-Fi
  # test binary at all.
  if(CONFIG_HQ_WIFI)
  set(WIFI_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/wifi)
  set(WIFI_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi)

  add_executable(wifi_tests
    ${WIFI_TEST_DIR}/wifi_tests_runner.c
    ${WIFI_TEST_DIR}/wifi_hal_mock.c
    ${WIFI_TEST_DIR}/wifi_hal_mock_test.c
    ${WIFI_TEST_DIR}/wifi_config_test.c
    ${WIFI_TEST_DIR}/wifi_utils_test.c
    ${WIFI_TEST_DIR}/wifi_mgmt_test.c
    ${WIFI_TEST_DIR}/wifi_mgmt_deinit_test.c
    # Wi-Fi module sources (without platform HAL — mock replaces it)
    ${WIFI_SRC_DIR}/wifi_managment.c
    ${WIFI_SRC_DIR}/wifi_config.c
    ${WIFI_SRC_DIR}/wifi_utils.c
  )

  target_include_directories(wifi_tests
    PRIVATE ${WIFI_SRC_DIR}
    PRIVATE ${WIFI_TEST_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(wifi_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    )
  endif()

  # WIFI_MGMT_TEST_OBSERVABILITY enables the test-only lifecycle snapshot API
  # inside wifi_managment.c/h.  It is defined only for this test
  # target; production builds and the other Wi-Fi test targets never define it.
  #
  # The platform ships no AP name/password default in a public
  # header anymore; wifi_managment.c still honors WIFI_AP_NAME /
  # WIFI_AP_PASSWORD as build-time overrides so examples can keep a historical
  # compile-time identity.  Supplying the historical values here lets the host
  # tests pin the "default behavior unchanged when never called" case against
  # the exact identity products currently expect.
  target_compile_definitions(wifi_tests PRIVATE
    OSAL_TESTS_AGGREGATE
    WIFI_MGMT_TEST_OBSERVABILITY
    WIFI_AP_NAME="Bimbrownik"
    WIFI_AP_PASSWORD="SuperTrudne1!-_"
  )

  target_link_libraries(wifi_tests
    hq_osal
    hq_cjson
    unity
    pthread
  )

  add_test(NAME wifi_tests COMMAND wifi_tests)
  set_tests_properties(wifi_tests PROPERTIES LABELS "unit;wifi")

  message(STATUS "Tests: Building Wi-Fi test application (wifi_tests)")

  # ---- POSIX Wi-Fi HAL lifecycle regression tests ----
  # Links the REAL POSIX HAL (not the mock) to verify the callback-quiescent,
  # session-operation-barrier, repeat-safe deinit contract: deinit-before-init,
  # init/deinit/deinit, partial primitive-init unwind (clean and leaving
  # CLEANUP_REQUIRED), pthread_create/join failures with a successful deinit
  # retry, admitted operations racing deinit, and events (timer and in-flight
  # callback) racing deinit.  WIFI_HAL_POSIX_TESTING turns on the HAL's
  # test-only failure-injection hooks; production builds never define it and
  # always call the real pthread APIs.
  if(CONFIG_HQ_PLATFORM_POSIX)
    add_executable(wifi_hal_posix_tests
      ${WIFI_TEST_DIR}/wifi_hal_posix_test.c
      ${WIFI_SRC_DIR}/platforms/posix/wifi_hal_driver.c
    )

    target_include_directories(wifi_hal_posix_tests
      PRIVATE ${WIFI_SRC_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
    )

    target_compile_definitions(wifi_hal_posix_tests PRIVATE WIFI_HAL_POSIX_TESTING)

    target_link_libraries(wifi_hal_posix_tests
      hq_osal
      unity
      pthread
    )

    add_test(NAME wifi_hal_posix_tests COMMAND wifi_hal_posix_tests)
    set_tests_properties(wifi_hal_posix_tests PROPERTIES LABELS "unit;wifi")

    message(STATUS "Tests: Building POSIX Wi-Fi HAL test application (wifi_hal_posix_tests)")
  endif()
  endif() # CONFIG_HQ_WIFI

  # ---- MQTT client tests (hq_mqtt) ----
  # The MQTT client is an optional component: its tests follow the same Kconfig
  # gate as the component itself, so a configuration without HQ_MQTT builds no
  # MQTT test binary at all.
  if(CONFIG_HQ_MQTT)
  add_executable(mqtt_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mqtt/mqtt_config_test.c
  )

  target_include_directories(mqtt_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_link_libraries(mqtt_tests
    hq_mqtt
    unity
    pthread
  )
  
  add_test(NAME mqtt_tests COMMAND mqtt_tests)
  set_tests_properties(mqtt_tests PROPERTIES LABELS "unit;mqtt")

  add_executable(mqtt_topic_filter_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mqtt/mqtt_topic_filter_test.c
  )

  target_include_directories(mqtt_topic_filter_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/private
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_link_libraries(mqtt_topic_filter_tests
    hq_mqtt
    unity
    pthread
  )

  add_test(NAME mqtt_topic_filter_tests COMMAND mqtt_topic_filter_tests)
  set_tests_properties(mqtt_topic_filter_tests PROPERTIES LABELS "unit;mqtt")

  # Compile the client once at the maximum subscription bound: the component
  # must stay valid at CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS=64.  The generated
  # configuration copy is identical to the profile's except for the bound.
  set(HQ_MQTT_MAX_CONFIG_DIR "${CMAKE_CURRENT_BINARY_DIR}/mqtt_max_subscriptions_config")
  file(MAKE_DIRECTORY "${HQ_MQTT_MAX_CONFIG_DIR}")
  file(READ "${HQ_CONFIG_HEADER}" _hq_mqtt_max_config)
  string(REGEX REPLACE
    "#define CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS[^\n]*"
    "#define CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS 64"
    _hq_mqtt_max_config "${_hq_mqtt_max_config}")
  file(WRITE "${HQ_MQTT_MAX_CONFIG_DIR}/hq_config.h" "${_hq_mqtt_max_config}")

  add_executable(mqtt_max_subscriptions_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mqtt/mqtt_max_subscriptions_test.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/mqtt_app.c
  )

  target_include_directories(mqtt_max_subscriptions_tests
    PRIVATE ${HQ_MQTT_MAX_CONFIG_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/private
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
  )

  target_link_libraries(mqtt_max_subscriptions_tests
    hq_mqtt
    hq_mongoose
    unity
    pthread
  )

  add_test(NAME mqtt_max_subscriptions_tests COMMAND mqtt_max_subscriptions_tests)
  set_tests_properties(mqtt_max_subscriptions_tests PROPERTIES LABELS "unit;mqtt")

  message(STATUS "Tests: Building MQTT topic filter test application (mqtt_topic_filter_tests)")
  message(STATUS "Tests: Building MQTT max-subscription test application (mqtt_max_subscriptions_tests)")
  endif() # CONFIG_HQ_MQTT

  # ---- MQTT safety observer + configuration gate tests ----
  # Exercises the real mqtt_app transport against an in-process mongoose MQTT
  # broker: observer fan-out (safety + client callbacks both fire), the
  # configuration-owner validation gate (rejected apply-config leaves the
  # transport disconnected and never reconnects) and the skip-verify /
  # SSL-off / raw-cert refusal cases.  POSIX only; no external broker needed.
  # The in-process broker is a Mongoose MQTT server, so these two harnesses
  # additionally require the Mongoose component.
  if(CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE)
  add_executable(mqtt_safety_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mqtt/mqtt_safety_gate_test.c
  )

  target_include_directories(mqtt_safety_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_link_libraries(mqtt_safety_tests
    hq_mqtt
    hq_mongoose
    unity
    pthread
  )

  add_test(NAME mqtt_safety_tests COMMAND mqtt_safety_tests)
  set_tests_properties(mqtt_safety_tests PROPERTIES LABELS "unit;mqtt")

  message(STATUS "Tests: Building MQTT safety gate test application (mqtt_safety_tests)")

  # ---- MQTT SUBACK result tests (in-process broker) ----
  add_executable(mqtt_suback_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mqtt/mqtt_suback_test.c
  )

  target_include_directories(mqtt_suback_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/private
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_link_libraries(mqtt_suback_tests
    hq_mqtt
    hq_mongoose
    unity
    pthread
  )

  add_test(NAME mqtt_suback_tests COMMAND mqtt_suback_tests)
  set_tests_properties(mqtt_suback_tests PROPERTIES LABELS "unit;mqtt")

  add_executable(mqtt_functional_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mqtt/mqtt_functional_test.c
  )

  target_include_directories(mqtt_functional_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/private
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_link_libraries(mqtt_functional_tests
    hq_mqtt
    hq_mongoose
    unity
    pthread
  )

  message(STATUS "Tests: Building MQTT functional test application (mqtt_functional_tests)")

  # ---- MQTT broker last-will integration test (real broker, plaintext 1887) ----
  # Drives the real mqtt_app against a plaintext Mosquitto the broker harness
  # starts: a clean mqtt_app_deinit() must not publish the will, while a
  # client process that dies without an MQTT DISCONNECT must make the broker
  # publish the retained will to an observer connected to the same broker.
  # A plaintext listener keeps this suite independent of the generated
  # certificate set; the will, not the PKI, is what it verifies.
  # The binary is not registered with ctest: it needs a broker, so the harness
  # (scripts/validate_broker_integration_tests.sh) runs it and reports NOT RUN
  # when no broker is available (the binary then exits with 77).
  add_executable(mqtt_will_broker_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mqtt/mqtt_will_broker_test.c
  )

  target_include_directories(mqtt_will_broker_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_link_libraries(mqtt_will_broker_tests
    hq_mqtt
    hq_mongoose
    unity
    pthread
  )

  message(STATUS "Tests: Building MQTT last-will broker test (mqtt_will_broker_tests)")
  endif() # CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE

  # ---- Mongoose process poll-thread invocation tests ----
  # Mongoose is an optional component: its tests follow the same Kconfig gate
  # as the component itself, so a configuration without HQ_MONGOOSE builds no
  # Mongoose test binary at all.
  if(CONFIG_HQ_MONGOOSE)
  add_executable(mongoose_process_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mongoose/mongoose_process_test.c
  )

  target_include_directories(mongoose_process_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(mongoose_process_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    )
  endif()

  target_link_libraries(mongoose_process_tests
    hq_mongoose
    unity
    pthread
  )

  add_test(NAME mongoose_process_tests COMMAND mongoose_process_tests)
  set_tests_properties(mongoose_process_tests PROPERTIES LABELS "unit;mongoose")

  message(STATUS "Tests: Building Mongoose process test application (mongoose_process_tests)")
  endif() # CONFIG_HQ_MONGOOSE

  # ---- Captive DNS server tests (codec + UDP service) ----
  # The captive DNS responder is part of the Wi-Fi HTTP provisioning feature
  # and is compiled into the Mongoose library only when provisioning is
  # enabled, so its tests follow the same gate.
  if(CONFIG_HQ_WIFI_PROVISIONING)
  add_executable(captive_dns_server_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mongoose/captive_dns_server_test.c
  )

  target_include_directories(captive_dns_server_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  target_link_libraries(captive_dns_server_tests
    hq_mongoose
    unity
    pthread
  )

  add_test(NAME captive_dns_server_tests COMMAND captive_dns_server_tests)
  set_tests_properties(captive_dns_server_tests PROPERTIES LABELS "unit;mongoose")

  message(STATUS "Tests: Building captive DNS server codec test application (captive_dns_server_tests)")

  # ---- Captive DNS UDP service lifecycle tests ----
  add_executable(captive_dns_server_lifecycle_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mongoose/captive_dns_server_lifecycle_test.c
  )

  target_include_directories(captive_dns_server_lifecycle_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(captive_dns_server_lifecycle_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    )
  endif()

  target_link_libraries(captive_dns_server_lifecycle_tests
    hq_mongoose
    unity
    pthread
  )

  add_test(NAME captive_dns_server_lifecycle_tests COMMAND captive_dns_server_lifecycle_tests)
  set_tests_properties(captive_dns_server_lifecycle_tests PROPERTIES LABELS "unit;mongoose")

  message(STATUS "Tests: Building captive DNS server lifecycle test application (captive_dns_server_lifecycle_tests)")

  # ---- Captive DNS UDP loopback test (POSIX only) ----
  add_executable(captive_dns_server_loopback_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/mongoose/captive_dns_server_loopback_test.c
  )

  target_include_directories(captive_dns_server_loopback_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(captive_dns_server_loopback_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    )
  endif()

  target_link_libraries(captive_dns_server_loopback_tests
    hq_mongoose
    unity
    pthread
  )

  add_test(NAME captive_dns_server_loopback_tests COMMAND captive_dns_server_loopback_tests)
  set_tests_properties(captive_dns_server_loopback_tests PROPERTIES LABELS "unit;mongoose")

  message(STATUS "Tests: Building captive DNS server loopback test application (captive_dns_server_loopback_tests)")
  endif() # CONFIG_HQ_WIFI_PROVISIONING (captive DNS tests)

  # Shared paths for the Wi-Fi HTTP provisioning test targets.
  set(WIFI_PROVISIONING_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/wifi_provisioning)
  set(WIFI_PROVISIONING_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi_provisioning)

  # ---- Wi-Fi HTTP provisioning application lifecycle tests ----
  # Only built when the optional provisioning component is enabled.
  # Each integration-style target compiles the shared test fixture
  # so it installs its own unique temporary littlefs image and tears down in
  # reverse ownership order (provisioning -> Wi-Fi -> Mongoose -> filesystem).
  if(CONFIG_HQ_WIFI_PROVISIONING)
    add_executable(wifi_http_provisioning_tests
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_http_provisioning_test.c
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_test_fixture.c
    )

    target_include_directories(wifi_http_provisioning_tests
      PRIVATE ${WIFI_PROVISIONING_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi_provisioning
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(wifi_http_provisioning_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_link_libraries(wifi_http_provisioning_tests
      hq_wifi_provisioning
      unity
      pthread
    )

    add_test(NAME wifi_http_provisioning_tests COMMAND wifi_http_provisioning_tests)
    set_tests_properties(wifi_http_provisioning_tests PROPERTIES LABELS "unit;wifi_provisioning")

    message(STATUS "Tests: Building Wi-Fi HTTP provisioning lifecycle test application (wifi_http_provisioning_tests)")

    # ---- Wi-Fi HTTP provisioning lifecycle robustness tests ----
    # Exercises repeated start/stop cycles, HTTP and DNS bind-failure rollback,
    # recovery after a failed start, and the guarantee that stopping
    # provisioning never deinitializes the shared Mongoose process (so MQTT
    # and ThingsBoard, which ride the same process, keep running).  Listener
    # failures are injected with real socket conflicts.  Registered as a
    # separate target so a lifecycle regression is isolated from the route
    # tests.
    # The source set mirrors the hq_wifi_provisioning/hq_wifi library wiring
    # (provisioning module + Wi-Fi management + the POSIX simulator HAL) but is
    # compiled directly into this binary so WIFI_PROVISIONING_TEST_OBSERVABILITY
    # enables the deterministic start-status test hooks (refused mode request,
    # started-without-AP) in the module under test.
    add_executable(wifi_http_provisioning_lifecycle_tests
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_http_provisioning_lifecycle_test.c
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_test_fixture.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_http_provisioning.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning.c
      ${WIFI_SRC_DIR}/wifi_managment.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
      ${WIFI_SRC_DIR}/wifi_config.c
      ${WIFI_SRC_DIR}/wifi_utils.c
      ${WIFI_SRC_DIR}/platforms/posix/wifi_hal_driver.c
    )

    target_include_directories(wifi_http_provisioning_lifecycle_tests
      PRIVATE ${WIFI_PROVISIONING_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi_provisioning
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi/platforms/posix
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(wifi_http_provisioning_lifecycle_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_compile_definitions(wifi_http_provisioning_lifecycle_tests PRIVATE
      WIFI_PROVISIONING_TEST_OBSERVABILITY=1
    )

    target_link_libraries(wifi_http_provisioning_lifecycle_tests
      hq_mongoose
      hq_osal
      hq_cjson
      unity
      pthread
    )

    add_test(NAME wifi_http_provisioning_lifecycle_tests COMMAND wifi_http_provisioning_lifecycle_tests)
    set_tests_properties(wifi_http_provisioning_lifecycle_tests PROPERTIES LABELS "unit;wifi_provisioning")

    message(STATUS "Tests: Building Wi-Fi HTTP provisioning lifecycle robustness test application (wifi_http_provisioning_lifecycle_tests)")

    # ---- Wi-Fi HTTP provisioning callback subscription tests ----
    # Verifies the status route's typed Wi-Fi event subscriptions are taken on
    # a clean start and released on every stop, across repeated cycles and
    # bind-failure rollbacks. The test compiles the provisioning module against
    # a mock Wi-Fi management API (which counts live subscriptions) while using
    # the real Mongoose process and captive DNS service, so no WiFiMgmt source
    # is linked here (that would pull in the real driver).
    add_executable(wifi_http_provisioning_subscription_tests
      ${CMAKE_CURRENT_SOURCE_DIR}/wifi_provisioning/wifi_http_provisioning_subscription_test.c
      ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi_provisioning/wifi_http_provisioning.c
      ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi_provisioning/wifi_provisioning.c
      ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi_provisioning/wifi_provisioning_controller.c
    )

    target_include_directories(wifi_http_provisioning_subscription_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_wifi_provisioning
      PRIVATE ${WIFI_SRC_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(wifi_http_provisioning_subscription_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_link_libraries(wifi_http_provisioning_subscription_tests
      hq_mongoose
      hq_osal
      hq_cjson
      unity
      pthread
    )

    add_test(NAME wifi_http_provisioning_subscription_tests COMMAND wifi_http_provisioning_subscription_tests)
    set_tests_properties(wifi_http_provisioning_subscription_tests PROPERTIES LABELS "unit;wifi_provisioning")

    message(STATUS "Tests: Building Wi-Fi HTTP provisioning callback subscription test application (wifi_http_provisioning_subscription_tests)")

    # ---- Wi-Fi HTTP provisioning status endpoint tests (mock Wi-Fi HAL) ----
    # Built only when the optional provisioning component is enabled.  The mock
    # HAL gives deterministic control over the Wi-Fi link state (connect
    # results and injected events), so this target compiles the Wi-Fi
    # management sources directly instead of linking the platform driver.

    add_executable(wifi_http_provisioning_status_tests
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_http_provisioning_status_test.c
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_test_fixture.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_http_provisioning.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning.c
      ${WIFI_SRC_DIR}/wifi_managment.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
      ${WIFI_SRC_DIR}/wifi_config.c
      ${WIFI_SRC_DIR}/wifi_utils.c
      ${WIFI_TEST_DIR}/wifi_hal_mock.c
    )

    target_include_directories(wifi_http_provisioning_status_tests
      PRIVATE ${WIFI_PROVISIONING_TEST_DIR}
      PRIVATE ${WIFI_PROVISIONING_SRC_DIR}
      PRIVATE ${WIFI_SRC_DIR}
      PRIVATE ${WIFI_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(wifi_http_provisioning_status_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    # Mock-based targets reseed the mock HAL through the shared fixture.
    target_compile_definitions(wifi_http_provisioning_status_tests PRIVATE
      WIFI_PROVISIONING_TEST_FIXTURE_MOCK_HAL
    )

    target_link_libraries(wifi_http_provisioning_status_tests
      hq_mongoose
      hq_osal
      hq_cjson
      unity
      pthread
    )

    add_test(NAME wifi_http_provisioning_status_tests COMMAND wifi_http_provisioning_status_tests)
    set_tests_properties(wifi_http_provisioning_status_tests PROPERTIES LABELS "unit;wifi_provisioning")

    message(STATUS "Tests: Building Wi-Fi HTTP provisioning status test application (wifi_http_provisioning_status_tests)")

    # ---- Wi-Fi HTTP provisioning scan endpoint tests (mock Wi-Fi HAL) ----
    # Exercises POST /api/v1/wifi/scans and GET /api/v1/wifi/networks against
    # the real HTTP listener, the shared Mongoose process, and the mock HAL so
    # scan start, in-flight window, completion, and failure can be driven
    # deterministically.
    add_executable(wifi_http_provisioning_scan_tests
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_http_provisioning_scan_test.c
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_test_fixture.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_http_provisioning.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning.c
      ${WIFI_SRC_DIR}/wifi_managment.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
      ${WIFI_SRC_DIR}/wifi_config.c
      ${WIFI_SRC_DIR}/wifi_utils.c
      ${WIFI_TEST_DIR}/wifi_hal_mock.c
    )

    target_include_directories(wifi_http_provisioning_scan_tests
      PRIVATE ${WIFI_PROVISIONING_TEST_DIR}
      PRIVATE ${WIFI_PROVISIONING_SRC_DIR}
      PRIVATE ${WIFI_SRC_DIR}
      PRIVATE ${WIFI_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(wifi_http_provisioning_scan_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    # Mock-based targets reseed the mock HAL through the shared fixture.
    target_compile_definitions(wifi_http_provisioning_scan_tests PRIVATE
      WIFI_PROVISIONING_TEST_FIXTURE_MOCK_HAL
    )

    target_link_libraries(wifi_http_provisioning_scan_tests
      hq_mongoose
      hq_osal
      hq_cjson
      unity
      pthread
    )

    add_test(NAME wifi_http_provisioning_scan_tests COMMAND wifi_http_provisioning_scan_tests)
    set_tests_properties(wifi_http_provisioning_scan_tests PROPERTIES LABELS "unit;wifi_provisioning")

    message(STATUS "Tests: Building Wi-Fi HTTP provisioning scan test application (wifi_http_provisioning_scan_tests)")

    # ---- Wi-Fi HTTP provisioning credential endpoint tests (mock Wi-Fi HAL) ----
    # Exercises POST /api/v1/wifi/credentials over the real HTTP listener
    # against the shared Mongoose process and the mock HAL so valid and invalid
    # submissions (byte-length, body-size, Content-Type, and JSON validation)
    # can be driven deterministically over HTTP.
    add_executable(wifi_http_provisioning_credentials_tests
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_http_provisioning_credentials_test.c
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_test_fixture.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_http_provisioning.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning.c
      ${WIFI_SRC_DIR}/wifi_managment.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
      ${WIFI_SRC_DIR}/wifi_config.c
      ${WIFI_SRC_DIR}/wifi_utils.c
      ${WIFI_TEST_DIR}/wifi_hal_mock.c
    )

    target_include_directories(wifi_http_provisioning_credentials_tests
      PRIVATE ${WIFI_PROVISIONING_TEST_DIR}
      PRIVATE ${WIFI_PROVISIONING_SRC_DIR}
      PRIVATE ${WIFI_SRC_DIR}
      PRIVATE ${WIFI_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(wifi_http_provisioning_credentials_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    # Mock-based targets reseed the mock HAL through the shared fixture.
    target_compile_definitions(wifi_http_provisioning_credentials_tests PRIVATE
      WIFI_PROVISIONING_TEST_FIXTURE_MOCK_HAL
    )

    target_link_libraries(wifi_http_provisioning_credentials_tests
      hq_mongoose
      hq_osal
      hq_cjson
      unity
      pthread
    )

    add_test(NAME wifi_http_provisioning_credentials_tests COMMAND wifi_http_provisioning_credentials_tests)
    set_tests_properties(wifi_http_provisioning_credentials_tests PROPERTIES LABELS "unit;wifi_provisioning")

    message(STATUS "Tests: Building Wi-Fi HTTP provisioning credential test application (wifi_http_provisioning_credentials_tests)")

    # ---- Wi-Fi HTTP provisioning disconnect endpoint tests (mock Wi-Fi HAL) ----
    # Exercises DELETE /api/v1/wifi/connection over the real HTTP listener
    # against the shared Mongoose process and the mock HAL so an accepted
    # asynchronous disconnect (connected and already-disconnected), an
    # un-requestable disconnect (Wi-Fi stopped -> stable service error), and
    # method rejection are driven deterministically over HTTP. Also proves the
    # provisioning HTTP listener and lifecycle stay reachable after a station
    # disconnect and that no response leaks credential data.
    add_executable(wifi_http_provisioning_disconnect_tests
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_http_provisioning_disconnect_test.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_http_provisioning.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning.c
      ${WIFI_SRC_DIR}/wifi_managment.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
      ${WIFI_SRC_DIR}/wifi_config.c
      ${WIFI_SRC_DIR}/wifi_utils.c
      ${WIFI_TEST_DIR}/wifi_hal_mock.c
    )

    target_include_directories(wifi_http_provisioning_disconnect_tests
      PRIVATE ${WIFI_PROVISIONING_SRC_DIR}
      PRIVATE ${WIFI_SRC_DIR}
      PRIVATE ${WIFI_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(wifi_http_provisioning_disconnect_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_link_libraries(wifi_http_provisioning_disconnect_tests
      hq_mongoose
      hq_osal
      hq_cjson
      unity
      pthread
    )

    add_test(NAME wifi_http_provisioning_disconnect_tests COMMAND wifi_http_provisioning_disconnect_tests)
    set_tests_properties(wifi_http_provisioning_disconnect_tests PROPERTIES LABELS "unit;wifi_provisioning")

    message(STATUS "Tests: Building Wi-Fi HTTP provisioning disconnect test application (wifi_http_provisioning_disconnect_tests)")

    # ---- Wi-Fi HTTP provisioning captive portal routing tests (mock Wi-Fi HAL) ----
    # Exercises the captive-check handling and fallback routing over the real
    # HTTP listener against the shared Mongoose process and the mock HAL:
    # Android /generate_204, Apple /hotspot-detect.html, and Windows /ncsi.txt
    # and /connecttest.txt probes all resolve to the portal; the portal root is
    # served directly; unknown browser GET routes redirect to the portal root;
    # API routes are never redirected; unsupported methods return 405 with
    # Allow: GET; and HTTPS is not intercepted (a raw TLS handshake receives no
    # portal response).
    add_executable(wifi_http_provisioning_captive_tests
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_http_provisioning_captive_test.c
      ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_test_fixture.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_http_provisioning.c
      ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning.c
      ${WIFI_SRC_DIR}/wifi_managment.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
      ${WIFI_SRC_DIR}/wifi_config.c
      ${WIFI_SRC_DIR}/wifi_utils.c
      ${WIFI_TEST_DIR}/wifi_hal_mock.c
    )

    target_include_directories(wifi_http_provisioning_captive_tests
      PRIVATE ${WIFI_PROVISIONING_TEST_DIR}
      PRIVATE ${WIFI_PROVISIONING_SRC_DIR}
      PRIVATE ${WIFI_SRC_DIR}
      PRIVATE ${WIFI_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CONFIG_DIR}
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(wifi_http_provisioning_captive_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    # Mock-based targets reseed the mock HAL through the shared fixture.
    target_compile_definitions(wifi_http_provisioning_captive_tests PRIVATE
      WIFI_PROVISIONING_TEST_FIXTURE_MOCK_HAL
    )

    target_link_libraries(wifi_http_provisioning_captive_tests
      hq_mongoose
      hq_osal
      hq_cjson
      unity
      pthread
    )

    add_test(NAME wifi_http_provisioning_captive_tests COMMAND wifi_http_provisioning_captive_tests)
    set_tests_properties(wifi_http_provisioning_captive_tests PROPERTIES LABELS "unit;wifi_provisioning")

    message(STATUS "Tests: Building Wi-Fi HTTP provisioning captive routing test application (wifi_http_provisioning_captive_tests)")

    # ---- Wi-Fi provisioning automatic fallback controller tests ----
    # Built only when CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK is enabled
    # (the controller source is compiled exclusively under that guard).
    # The controller is linked against lightweight mocks of the Wi-Fi
    # management and provisioning lifecycle APIs so the policy can be driven
    # deterministically by injecting typed events.
    if(CONFIG_HQ_WIFI_PROVISIONING_AUTO_FALLBACK)
      add_executable(wifi_provisioning_controller_tests
        ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_controller_test.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
      )

      target_include_directories(wifi_provisioning_controller_tests
        PRIVATE ${WIFI_PROVISIONING_SRC_DIR}
        PRIVATE ${WIFI_SRC_DIR}
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
        PRIVATE ${HQ_CONFIG_DIR}
      )

      if(CONFIG_HQ_PLATFORM_POSIX)
        target_include_directories(wifi_provisioning_controller_tests
          PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
        )
      endif()

      target_link_libraries(wifi_provisioning_controller_tests
        unity
        pthread
      )

      add_test(NAME wifi_provisioning_controller_tests COMMAND wifi_provisioning_controller_tests)
      set_tests_properties(wifi_provisioning_controller_tests PROPERTIES LABELS "unit;wifi_provisioning")

      message(STATUS "Tests: Building Wi-Fi provisioning controller test application (wifi_provisioning_controller_tests)")

      # ---- Wi-Fi provisioning automatic fallback end-to-end flow tests ----
      # Drives the complete provisioning flow in the documented
      # ownership order (OSAL -> Mongoose -> Wi-Fi management -> provisioning)
      # against the real provisioning application, the real Wi-Fi management
      # layer and the mock Wi-Fi HAL. Covers the host-side behaviors required
      # for the ESP provisioning example: DNS responses, credential
      # persistence (wifi_ap.json), and the STA-only transition after the
      # success grace period.
      add_executable(wifi_provisioning_fallback_flow_tests
        ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_fallback_flow_test.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_http_provisioning.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
        ${WIFI_SRC_DIR}/wifi_managment.c
        ${WIFI_SRC_DIR}/wifi_config.c
        ${WIFI_SRC_DIR}/wifi_utils.c
        ${WIFI_TEST_DIR}/wifi_hal_mock.c
      )

      target_include_directories(wifi_provisioning_fallback_flow_tests
        PRIVATE ${WIFI_PROVISIONING_SRC_DIR}
        PRIVATE ${WIFI_SRC_DIR}
        PRIVATE ${WIFI_TEST_DIR}
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
        PRIVATE ${HQ_CONFIG_DIR}
        PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      )

      if(CONFIG_HQ_PLATFORM_POSIX)
        target_include_directories(wifi_provisioning_fallback_flow_tests
          PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
        )
      endif()

      target_link_libraries(wifi_provisioning_fallback_flow_tests
        hq_mongoose
        hq_osal
        hq_cjson
        unity
        pthread
      )

      target_compile_definitions(wifi_provisioning_fallback_flow_tests
        PRIVATE WIFI_PROVISIONING_TEST_OBSERVABILITY=1
      )

      add_test(NAME wifi_provisioning_fallback_flow_tests COMMAND wifi_provisioning_fallback_flow_tests)
      set_tests_properties(wifi_provisioning_fallback_flow_tests PROPERTIES LABELS "unit;wifi_provisioning")

      message(STATUS "Tests: Building Wi-Fi provisioning fallback flow test application (wifi_provisioning_fallback_flow_tests)")
# ---- Wi-Fi provisioning deterministic race regression tests ----
      # Barrier-driven reproduction of the former pre-fix ordering races: delayed
      # HAL init (early GOT_IP must be dropped until readiness), concurrent
      # Mongoose invocations, grace expiry racing a disconnect + controller
      # deinit, and teardown while a provisioning listener operation is pending.
      add_executable(wifi_provisioning_race_tests
        ${WIFI_PROVISIONING_TEST_DIR}/wifi_provisioning_race_test.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_http_provisioning.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning.c
        ${WIFI_PROVISIONING_SRC_DIR}/wifi_provisioning_controller.c
        ${WIFI_SRC_DIR}/wifi_managment.c
        ${WIFI_SRC_DIR}/wifi_config.c
        ${WIFI_SRC_DIR}/wifi_utils.c
        ${WIFI_TEST_DIR}/wifi_hal_mock.c
      )

      target_include_directories(wifi_provisioning_race_tests
        PRIVATE ${WIFI_PROVISIONING_SRC_DIR}
        PRIVATE ${WIFI_SRC_DIR}
        PRIVATE ${WIFI_TEST_DIR}
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
        PRIVATE ${HQ_CONFIG_DIR}
        PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      )

      if(CONFIG_HQ_PLATFORM_POSIX)
        target_include_directories(wifi_provisioning_race_tests
          PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
        )
      endif()

      target_link_libraries(wifi_provisioning_race_tests
        hq_mongoose
        hq_osal
        hq_cjson
        unity
        pthread
      )

      target_compile_definitions(wifi_provisioning_race_tests
        PRIVATE WIFI_PROVISIONING_TEST_OBSERVABILITY=1
      )

      # Optional focused sanitizer build.  HQ_SANITIZE=none is the
      # default and adds no flags.  "address" enables AddressSanitizer +
      # UndefinedBehaviorSanitizer (GCC/clang); "thread" enables the clang-only
      # ThreadSanitizer data-race detector where the compiler supports it.
      if(HQ_SANITIZE MATCHES "address|undefined")
        target_compile_options(wifi_provisioning_race_tests PRIVATE
          "-fsanitize=address,undefined" "-fno-omit-frame-pointer"
        )
        target_link_options(wifi_provisioning_race_tests PRIVATE
          "-fsanitize=address,undefined"
        )
      elseif(HQ_SANITIZE STREQUAL "thread")
        target_compile_options(wifi_provisioning_race_tests PRIVATE "-fsanitize=thread")
        target_link_options(wifi_provisioning_race_tests PRIVATE "-fsanitize=thread")
      endif()
      # When the toolchain keeps the sanitizer runtime in a separate package/
      # location (e.g. Fedora libasan/libubsan/libtsan are not installed), point
      # the link at a user-local copy so `-lasan`/`-lubsan`/`-ltsan` resolve to a
      # real shared object instead of the compiler's absent default.
      if(HQ_SANITIZE_RUNTIME_DIR)
        target_link_options(wifi_provisioning_race_tests PRIVATE
          "-L${HQ_SANITIZE_RUNTIME_DIR}"
        )
      endif()

      add_test(NAME wifi_provisioning_race_tests COMMAND wifi_provisioning_race_tests)
      set_tests_properties(wifi_provisioning_race_tests PROPERTIES LABELS "unit;wifi_provisioning")

      message(STATUS "Tests: Building Wi-Fi provisioning race regression test application (wifi_provisioning_race_tests)")
    endif()
  endif()

  # ---- ThingsBoard client tests (uses mock MQTT) ----
  # The ThingsBoard integration is an optional component (CONFIG_HQ_THINGSBOARD).
  # Its test targets compile the component sources directly, so they follow the
  # same Kconfig gate: a configuration that disables the component builds no
  # ThingsBoard test binary at all.
  if(CONFIG_HQ_THINGSBOARD)
  set(TB_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/thingsboard)
  set(TB_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_thingsboard)

  # ---- ThingsBoard identity store tests ----
  # The identity store belongs to the integration component; its tests live
  # in tests/thingsboard so no tb_* header is included outside it. The suite
  # compiles the identity store and its JSON document helper directly against
  # the in-memory OSAL file double.
  add_executable(tb_identity_tests
    ${TB_TEST_DIR}/tb_identity_tests.c
    ${CMAKE_CURRENT_SOURCE_DIR}/app_services/osal_file_mock.c
    ${TB_SRC_DIR}/tb_identity.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_app_services/hq_json_doc.c
    ${HQ_CJSON_SOURCES}
  )

  target_include_directories(tb_identity_tests
    PRIVATE ${TB_SRC_DIR}/include
    PRIVATE ${TB_TEST_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/app_services
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_app_services/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    PRIVATE ${HQ_CONFIG_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unity/src
  )

  target_compile_definitions(tb_identity_tests PRIVATE CONFIG_HQ_PLATFORM_POSIX)
  target_compile_options(tb_identity_tests PRIVATE -Wall -Wextra -Werror -Wpedantic)
  set_source_files_properties(${HQ_CJSON_SOURCES}
    PROPERTIES COMPILE_OPTIONS "-w")

  target_link_libraries(tb_identity_tests
    unity
    pthread
  )

  add_test(NAME tb_identity_tests COMMAND tb_identity_tests)
  set_tests_properties(tb_identity_tests PROPERTIES LABELS "unit;thingsboard")

  message(STATUS "Tests: Building ThingsBoard identity test application (tb_identity_tests)")

  add_executable(tb_tests
    ${TB_TEST_DIR}/tb_tests.c
    ${TB_TEST_DIR}/tb_test_common.c
    ${TB_TEST_DIR}/tb_tests_client.c
    ${TB_TEST_DIR}/tb_tests_telemetry.c
    ${TB_TEST_DIR}/tb_tests_attributes_rpc.c
    ${TB_TEST_DIR}/tb_tests_provision_claim_fwu.c
    ${TB_TEST_DIR}/tb_tests_enrollment.c
    ${TB_TEST_DIR}/tb_tests_state_sync.c
    ${TB_TEST_DIR}/tb_tests_integration.c
    ${TB_TEST_DIR}/mqtt_app_mock.c
    # ThingsBoard module sources (linked against mock, not real mqtt_app)
    ${TB_SRC_DIR}/tb_client.c
    ${TB_SRC_DIR}/tb_telemetry.c
    ${TB_SRC_DIR}/tb_attributes.c
    ${TB_SRC_DIR}/tb_rpc.c
    ${TB_SRC_DIR}/tb_state_sync.c
    ${TB_SRC_DIR}/tb_provision.c
    ${TB_SRC_DIR}/tb_enrollment.c
    ${TB_SRC_DIR}/tb_claim.c
    ${TB_SRC_DIR}/tb_firmware_update.c
    ${TB_SRC_DIR}/tb_integration.c
  )

  target_include_directories(tb_tests
    PRIVATE ${TB_SRC_DIR}/include
    PRIVATE ${TB_TEST_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_integration/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    PRIVATE ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(tb_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    )
  endif()

  target_link_libraries(tb_tests
    hq_osal
    hq_cjson
    unity
    pthread
  )

  add_test(NAME tb_tests COMMAND tb_tests)
  set_tests_properties(tb_tests PROPERTIES LABELS "unit;thingsboard")

  message(STATUS "Tests: Building ThingsBoard test application (tb_tests)")

  # ---- ThingsBoard broker integration reconnect test (real mqtt_app) ----
  add_executable(tb_reconnect_integration_tests
    ${TB_TEST_DIR}/tb_reconnect_integration_test.c
    ${TB_SRC_DIR}/tb_client.c
    ${TB_SRC_DIR}/tb_telemetry.c
    ${TB_SRC_DIR}/tb_attributes.c
    ${TB_SRC_DIR}/tb_rpc.c
    ${TB_SRC_DIR}/tb_provision.c
    ${TB_SRC_DIR}/tb_claim.c
    ${TB_SRC_DIR}/tb_firmware_update.c
  )

  target_include_directories(tb_reconnect_integration_tests
    PRIVATE ${TB_SRC_DIR}/include
    PRIVATE ${TB_TEST_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    PRIVATE ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(tb_reconnect_integration_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    )
  endif()

  target_link_libraries(tb_reconnect_integration_tests
    hq_osal
    hq_mqtt
    hq_mongoose
    hq_cjson
    unity
    pthread
  )

  message(STATUS "Tests: Building ThingsBoard reconnect integration test (tb_reconnect_integration_tests)")

  # ---- ThingsBoard TLS broker integration test (real mqtt_app) ----
  add_executable(tb_tls_integration_tests
    ${TB_TEST_DIR}/tb_tls_integration_test.c
    ${TB_SRC_DIR}/tb_client.c
    ${TB_SRC_DIR}/tb_telemetry.c
    ${TB_SRC_DIR}/tb_attributes.c
    ${TB_SRC_DIR}/tb_rpc.c
    ${TB_SRC_DIR}/tb_provision.c
    ${TB_SRC_DIR}/tb_claim.c
    ${TB_SRC_DIR}/tb_firmware_update.c
  )

  target_include_directories(tb_tls_integration_tests
    PRIVATE ${TB_SRC_DIR}/include
    PRIVATE ${TB_TEST_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    PRIVATE ${HQ_CONFIG_DIR}
  )

  if(CONFIG_HQ_PLATFORM_POSIX)
    target_include_directories(tb_tls_integration_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
    )
  endif()

  target_link_libraries(tb_tls_integration_tests
    hq_osal
    hq_mqtt
    hq_mongoose
    hq_cjson
    unity
    pthread
  )

  message(STATUS "Tests: Building ThingsBoard TLS integration test (tb_tls_integration_tests)")
  endif() # CONFIG_HQ_THINGSBOARD

  # ---- Home Assistant discovery document tests ----
  # ha_discovery.c is the pure-logic builder of the Home Assistant integration
  # (cJSON only: no OSAL, no transport, no configuration), so the suite compiles
  # it directly and compares the generated documents with the reference
  # documents of the Home Assistant MQTT discovery format. It is registered in
  # every profile, whatever integration the profile selects, so the wire format
  # of the second integration stays verified even in a ThingsBoard image.
  add_executable(hq_homeassistant_discovery_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/hq_homeassistant/ha_discovery_test.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_homeassistant/ha_discovery.c
    ${HQ_CJSON_SOURCES}
  )

  target_include_directories(hq_homeassistant_discovery_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_homeassistant/include
    PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/unity/src
  )

  target_compile_options(hq_homeassistant_discovery_tests PRIVATE
    -Wall -Wextra -Werror -Wpedantic)
  set_source_files_properties(${HQ_CJSON_SOURCES}
    PROPERTIES COMPILE_OPTIONS "-w")

  target_link_libraries(hq_homeassistant_discovery_tests
    unity
  )

  add_test(NAME hq_homeassistant_discovery_tests
    COMMAND hq_homeassistant_discovery_tests)
  set_tests_properties(hq_homeassistant_discovery_tests PROPERTIES
    LABELS "unit;integrations;homeassistant")

  message(STATUS "Tests: Building Home Assistant discovery test application (hq_homeassistant_discovery_tests)")

  # ---- Home Assistant integration tests (uses the mqtt_app mock) ----
  # The integration component is optional (CONFIG_HQ_HOMEASSISTANT): its test
  # target compiles the component sources directly and follows the same Kconfig
  # gate, so a configuration that selects another integration builds no Home
  # Assistant test binary at all. The mock is the mqtt_app.h double of the
  # ThingsBoard suite (it implements the MQTT client API, not ThingsBoard).
  if(CONFIG_HQ_HOMEASSISTANT)
    set(HA_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/hq_homeassistant)
    set(HA_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_homeassistant)

    add_executable(hq_homeassistant_tests
      ${HA_TEST_DIR}/ha_integration_test.c
      ${CMAKE_CURRENT_SOURCE_DIR}/thingsboard/mqtt_app_mock.c
      ${HA_SRC_DIR}/ha_discovery.c
      ${HA_SRC_DIR}/ha_integration.c
      ${HQ_CJSON_SOURCES}
    )

    target_include_directories(hq_homeassistant_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../examples/common
      PRIVATE ${HA_SRC_DIR}/include
      PRIVATE ${HA_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/thingsboard
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_integration/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(hq_homeassistant_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    # The entity table generated from contracts/devices/rgb_lamp.yaml (ARCH-21)
    # must be accepted by the adapter: the generated header is a build artefact
    # in the build directory, and the case is compiled in when the tooling
    # modules (PyYAML, jsonschema) are importable.
    include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/codegen.cmake)
    execute_process(
      COMMAND "${HQ_PYTHON_EXECUTABLE}" -c "import yaml, jsonschema"
      RESULT_VARIABLE HQ_CODEGEN_MODULES_RESULT OUTPUT_QUIET ERROR_QUIET)
    if(HQ_CODEGEN_MODULES_RESULT EQUAL 0)
      hq_codegen_contract_header(
        ${HQ_REPO_ROOT}/contracts/devices/rgb_lamp.yaml HQ_RGB_LAMP_HEADER)
      target_sources(hq_homeassistant_tests PRIVATE ${HQ_RGB_LAMP_HEADER})
      target_include_directories(hq_homeassistant_tests PRIVATE ${HQ_CODEGEN_OUT_DIR})
      target_compile_definitions(hq_homeassistant_tests PRIVATE HQ_TEST_GENERATED_ENTITIES=1)
    else()
      message(STATUS "Tests: PyYAML/jsonschema missing, generated-entity case of hq_homeassistant_tests skipped")
    endif()

    target_compile_options(hq_homeassistant_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_homeassistant_tests
      hq_osal
      unity
      pthread
    )

    add_test(NAME hq_homeassistant_tests COMMAND hq_homeassistant_tests)
    set_tests_properties(hq_homeassistant_tests PROPERTIES
      LABELS "unit;integrations;homeassistant")

    message(STATUS "Tests: Building Home Assistant integration test application (hq_homeassistant_tests)")

    # ---- Home Assistant verified-TLS transport composition ----
    # Drives the real adapter against the REAL mqtt_config codec (the one that
    # resolves `/cert/...` paths, keeps the verified snapshot and registers the
    # configuration-owner gate) while mqtt_app stays the recording double
    # (MQTT_APP_MOCK_REAL_CONFIG compiles the mqtt_config stand-in of the double
    # out, so exactly one definition of the codec is linked). Certificates are
    # generated into the mounted test filesystem; nothing leaves the process.
    add_executable(hq_homeassistant_verified_transport_tests
      ${HA_TEST_DIR}/ha_verified_transport_test.c
      ${CMAKE_CURRENT_SOURCE_DIR}/thingsboard/mqtt_app_mock.c
      ${HA_SRC_DIR}/ha_discovery.c
      ${HA_SRC_DIR}/ha_integration.c
      ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/mqtt_config.c
      ${HQ_CJSON_SOURCES}
    )

    target_include_directories(hq_homeassistant_verified_transport_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../examples/common
      PRIVATE ${HA_SRC_DIR}/include
      PRIVATE ${HA_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/thingsboard
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_integration/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(hq_homeassistant_verified_transport_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_compile_definitions(hq_homeassistant_verified_transport_tests
      PRIVATE MQTT_APP_MOCK_REAL_CONFIG)

    target_compile_options(hq_homeassistant_verified_transport_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_homeassistant_verified_transport_tests
      hq_osal
      unity
      pthread
    )

    add_test(NAME hq_homeassistant_verified_transport_tests
      COMMAND hq_homeassistant_verified_transport_tests)
    set_tests_properties(hq_homeassistant_verified_transport_tests PROPERTIES
      LABELS "unit;integrations;homeassistant")

    message(STATUS "Tests: Building Home Assistant verified transport test application (hq_homeassistant_verified_transport_tests)")
  endif() # CONFIG_HQ_HOMEASSISTANT

  # ---- Home Assistant availability will against a real broker ----
  # Drives the real hq_homeassistant adapter (and therefore the real mqtt_app)
  # against the plaintext Mosquitto the broker harness starts on
  # 127.0.0.1:1888: an uncleanly killed session must make the broker publish the
  # availability will (`offline`, retained), and a clean
  # hq_integration_deinit() must publish `offline` itself without the broker
  # publishing a will on top of it.
  #
  # The suite compiles the adapter sources directly, so - like the discovery
  # tests - it is registered in every profile that ships the MQTT client and the
  # Mongoose transport, whatever integration the profile selects. The binary is
  # not registered with ctest: it needs a broker, so the harness
  # (scripts/validate_broker_integration_tests.sh) runs it and reports NOT RUN
  # when no broker is available (the binary then exits with 77).
  if(CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE)
    set(HA_WILL_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/hq_homeassistant)
    set(HA_WILL_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_homeassistant)

    add_executable(hq_homeassistant_will_broker_tests
      ${HA_WILL_TEST_DIR}/ha_will_broker_test.c
      ${HA_WILL_SRC_DIR}/ha_discovery.c
      ${HA_WILL_SRC_DIR}/ha_integration.c
      ${HQ_CJSON_SOURCES}
    )

    target_include_directories(hq_homeassistant_will_broker_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../examples/common
      PRIVATE ${HA_WILL_SRC_DIR}/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_integration/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(hq_homeassistant_will_broker_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_compile_options(hq_homeassistant_will_broker_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_homeassistant_will_broker_tests
      hq_osal
      hq_mqtt
      hq_mongoose
      hq_cjson
      unity
      pthread
    )

    message(STATUS "Tests: Building Home Assistant availability will broker test (hq_homeassistant_will_broker_tests)")
  endif() # CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE

  # ---- Home Assistant dimmable light against a real broker ----
  # Drives the real adapter and the real mqtt_app against the plaintext
  # Mosquitto the broker harness starts on 127.0.0.1:1889: the discovery
  # documents of the whole example entity set, the on/off and brightness
  # command flow of the dimmable light (including the result topic), and the
  # rejection of an out-of-bounds brightness - all on the wire, as Home
  # Assistant sees them.
  #
  # Like the will suite it compiles the adapter sources directly and is
  # registered in every profile that ships the MQTT client and the Mongoose
  # transport. The binary is not registered with ctest: it needs a broker, so
  # scripts/validate_broker_integration_tests.sh runs it and reports NOT RUN
  # when no broker is available (the binary then exits with 77).
  if(CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE)
    set(HA_BROKER_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/hq_homeassistant)
    set(HA_BROKER_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_homeassistant)

    add_executable(hq_homeassistant_broker_tests
      ${HA_BROKER_TEST_DIR}/ha_broker_test.c
      ${HA_BROKER_SRC_DIR}/ha_discovery.c
      ${HA_BROKER_SRC_DIR}/ha_integration.c
      ${HQ_CJSON_SOURCES}
    )

    target_include_directories(hq_homeassistant_broker_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../examples/common
      PRIVATE ${HA_BROKER_SRC_DIR}/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_integration/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(hq_homeassistant_broker_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_compile_options(hq_homeassistant_broker_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_homeassistant_broker_tests
      hq_osal
      hq_mqtt
      hq_mongoose
      hq_cjson
      unity
      pthread
    )

    message(STATUS "Tests: Building Home Assistant dimmable light broker test (hq_homeassistant_broker_tests)")

    # ---- Home Assistant adapter over mutual TLS against a real broker ----
    # The mTLS end-to-end case: the adapter connects through the
    # verified-transport composition (mqtts:// + CA + client
    # certificate/key) to a TLS Mosquitto that demands a client certificate.
    # The certificates come from scripts/generate_mqtt_test_certs.sh (and the
    # harness-generated unknown-CA/hostname-mismatch set under the gitignored
    # build/ha_mtls_certs/), handed over through environment variables; no
    # certificate
    # or key is committed and the suite prints none.  Discovery, state and
    # availability publications are asserted on the wire, the availability
    # will is observed on an unclean kill, and the negative cases
    # (unknown client CA, hostname mismatch, plaintext against the TLS port)
    # run with verification never bypassed.
    #
    # The binary is not registered with ctest: it needs the harness brokers,
    # so scripts/validate_broker_integration_tests.sh (section 1e) runs it and
    # reports NOT RUN when no broker or no certificates are available (the
    # binary then exits with 77).
    add_executable(hq_homeassistant_mtls_broker_tests
      ${HA_BROKER_TEST_DIR}/ha_mtls_broker_test.c
      ${HA_BROKER_SRC_DIR}/ha_discovery.c
      ${HA_BROKER_SRC_DIR}/ha_integration.c
      ${HQ_CJSON_SOURCES}
    )

    target_include_directories(hq_homeassistant_mtls_broker_tests
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../examples/common
      PRIVATE ${HA_BROKER_SRC_DIR}/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_integration/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(hq_homeassistant_mtls_broker_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_compile_options(hq_homeassistant_mtls_broker_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_homeassistant_mtls_broker_tests
      hq_osal
      hq_mqtt
      hq_mongoose
      hq_cjson
      unity
      pthread
    )

    message(STATUS "Tests: Building Home Assistant mTLS broker test (hq_homeassistant_mtls_broker_tests)")
  endif() # CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE

  # ---- Node-RED bridge tests (uses the mqtt_app mock) ----
  # The component is compiled from source here, so the hq/v1 session behaviour
  # of the Node-RED bridge (will, meta, availability, state envelope, deinit) is
  # verified in every profile that ships the MQTT client, whatever integration
  # the profile selects. The mock is the mqtt_app.h double of the ThingsBoard
  # suite.
  if(CONFIG_HQ_MQTT)
    set(NR_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/hq_nodered)
    set(NR_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_nodered)

    add_executable(hq_nodered_tests
      ${NR_TEST_DIR}/nodered_integration_test.c
      ${CMAKE_CURRENT_SOURCE_DIR}/thingsboard/mqtt_app_mock.c
      ${NR_SRC_DIR}/nodered_integration.c
      ${HQ_CJSON_SOURCES}
    )

    target_include_directories(hq_nodered_tests
      PRIVATE ${NR_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/thingsboard
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_integration/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(hq_nodered_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_compile_options(hq_nodered_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)
    # The suite observes the timer callbacks of the bridge.
    target_link_options(hq_nodered_tests PRIVATE
      -Wl,--wrap=osal_timer_create)

    target_link_libraries(hq_nodered_tests
      hq_osal
      unity
      pthread
    )

    add_test(NAME hq_nodered_tests COMMAND hq_nodered_tests)
    set_tests_properties(hq_nodered_tests PROPERTIES
      LABELS "unit;integrations;nodered")

    message(STATUS "Tests: Building Node-RED bridge integration test application (hq_nodered_tests)")
  endif() # CONFIG_HQ_MQTT

  # ---- Node-RED bridge against a real broker ----
  # Drives the real component and the real mqtt_app against the plaintext
  # Mosquitto the broker harness starts on 127.0.0.1:1890: the retained `meta`,
  # `availability` and `state` documents of a session, their replay to a new
  # subscriber, and the availability of the session at both ends (the broker
  # last will on an unclean loss, `offline` published by hq_integration_deinit()
  # on a clean shutdown).
  #
  # The binary is not registered with ctest: it needs a broker, so
  # scripts/validate_broker_integration_tests.sh runs it and reports NOT RUN
  # when no broker is available (the binary then exits with 77).
  if(CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE)
    # Set again here: this block is self-contained, so a profile that ships
    # Mongoose without the MQTT client never depends on the block above.
    set(NR_BROKER_TEST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/hq_nodered)
    set(NR_BROKER_SRC_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_nodered)

    add_executable(hq_nodered_broker_tests
      ${NR_BROKER_TEST_DIR}/nodered_broker_test.c
      ${NR_BROKER_SRC_DIR}/nodered_integration.c
      ${HQ_CJSON_SOURCES}
    )

    target_include_directories(hq_nodered_broker_tests
      PRIVATE ${NR_BROKER_TEST_DIR}
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/integrations/hq_integration/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mqtt/include
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/connectivity/hq_mongoose
      PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/include
      PRIVATE ${HQ_CJSON_INCLUDE_DIRS}
      PRIVATE ${HQ_CONFIG_DIR}
    )

    if(CONFIG_HQ_PLATFORM_POSIX)
      target_include_directories(hq_nodered_broker_tests
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/hq_osal/posix
      )
    endif()

    target_compile_options(hq_nodered_broker_tests PRIVATE
      -Wall -Wextra -Werror -Wpedantic)

    target_link_libraries(hq_nodered_broker_tests
      hq_osal
      hq_mqtt
      hq_mongoose
      hq_cjson
      unity
      pthread
    )

    message(STATUS "Tests: Building Node-RED bridge broker test (hq_nodered_broker_tests)")
  endif() # CONFIG_HQ_MQTT AND CONFIG_HQ_MONGOOSE

  # ---- Python tooling tests (tools/check_deps.py, tools/codegen) ----
  # The tooling needs the standard library, PyYAML and jsonschema (all declared
  # in pyproject.toml) plus pytest for the suites themselves. The interpreter is
  # probed in the same order as the configuration generator: the configured
  # PYTHON, the first python3 in PATH, and finally the repository virtualenv.
  # The test is registered only when one of them can import pytest, so a machine
  # without pytest still configures and builds the C test suites.
  set(_hq_tools_python_candidates "")
  if(DEFINED PYTHON AND NOT PYTHON STREQUAL "")
    list(APPEND _hq_tools_python_candidates "${PYTHON}")
  endif()
  find_program(_hq_path_python NAMES python3 python)
  if(_hq_path_python)
    list(APPEND _hq_tools_python_candidates "${_hq_path_python}")
  endif()
  if(EXISTS "${HQ_REPO_ROOT}/.venv/bin/python")
    list(APPEND _hq_tools_python_candidates "${HQ_REPO_ROOT}/.venv/bin/python")
  endif()

  set(_hq_tools_python "")
  foreach(_hq_candidate IN LISTS _hq_tools_python_candidates)
    execute_process(
      COMMAND "${_hq_candidate}" -c "import pytest, yaml, jsonschema"
      RESULT_VARIABLE _hq_pytest_available
      OUTPUT_QUIET
      ERROR_QUIET
    )
    if(_hq_pytest_available EQUAL 0)
      set(_hq_tools_python "${_hq_candidate}")
      break()
    endif()
  endforeach()

  if(_hq_tools_python)
    add_test(
      NAME tools_tests
      COMMAND ${_hq_tools_python} -m pytest ${CMAKE_CURRENT_SOURCE_DIR}/tools -q
    )
    set_tests_properties(tools_tests PROPERTIES LABELS "unit;tools")
    message(STATUS "Tests: Registering Python tooling tests (tools_tests) with ${_hq_tools_python}")
  else()
    message(STATUS "Tests: pytest not available, skipping the Python tooling tests")
  endif()
  unset(_hq_tools_python_candidates)
  unset(_hq_tools_python)
  unset(_hq_candidate)
  unset(_hq_pytest_available)

  # HQ_SANITIZE=address also instruments the domain components and their tests,
  # where the toolchain can build and run an AddressSanitizer program.
  if(HQ_SANITIZE STREQUAL "address")
    include(CheckCSourceRuns)
    set(CMAKE_REQUIRED_FLAGS "-fsanitize=address")
    set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=address")
    if(HQ_SANITIZE_RUNTIME_DIR)
      list(APPEND CMAKE_REQUIRED_LINK_OPTIONS "-L${HQ_SANITIZE_RUNTIME_DIR}")
    endif()
    check_c_source_runs("int main(void) { return 0; }"
                        HQ_HAS_ADDRESS_SANITIZER)
    unset(CMAKE_REQUIRED_FLAGS)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)

    if(HQ_HAS_ADDRESS_SANITIZER)
      foreach(domain hq_liveness hq_entity hq_entity_blocks hq_puzzle)
        foreach(target ${domain} ${domain}_tests)
          if(TARGET ${target})
            target_compile_options(${target} PRIVATE
              -fsanitize=address -fno-omit-frame-pointer)
            # PUBLIC: whatever links the component needs the runtime too.
            target_link_options(${target} PUBLIC -fsanitize=address)
            if(HQ_SANITIZE_RUNTIME_DIR)
              target_link_options(${target} PUBLIC
                "-L${HQ_SANITIZE_RUNTIME_DIR}")
            endif()
          endif()
        endforeach()
      endforeach()
    else()
      message(WARNING "AddressSanitizer is not available: "
                      "the domain tests are built without it")
    endif()
  endif()

else()
  message(STATUS "Tests: ESP-IDF tests are built as separate projects")
endif()

add_library(hq_tests INTERFACE)
