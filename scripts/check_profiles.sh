#!/usr/bin/env bash
#
# scripts/check_profiles.sh — configuration gate for hq_platform
#
# Two groups of checks, both driven by the defconfig files themselves (a profile
# is a defconfig, and the defconfig is the only source of truth):
#
#   1. Positive: every defconfig in defconfig/ must configure and build.
#
#        * POSIX profiles are built with the host toolchain
#          (tests and examples enabled, the same flags as the documented
#          developer build).
#        * ESP profiles need ESP-IDF: they are built with the root ESP-IDF
#          project when IDF_PATH is exported and skipped (never reported as
#          passed) otherwise. A `# hq-idf-targets:` comment selects the targets;
#          without one, IDF_TARGET (or esp32) is used.
#        * The *_core_only profiles additionally run their unit tests
#          (`ctest -L unit`): they are the reference images of the M2 exit
#          criterion (core only, no connectivity), and a green build alone does
#          not prove that the core components still work without the network
#          stack. Every other test of those trees belongs to a component that
#          the profile does not build, so the selection is exactly the core
#          test set.
#
# Before the negative group, the reference example examples/core_cli is
# checked on both targets: its POSIX binary must come out of the
# posix_core_only profile (and its smoke test runs with the core tests), and
# its standalone ESP-IDF project must build when ESP-IDF is available.
#
# The escape-room ESP projects (examples/escape_room/esp/{node,mqtt_node,
# gateway}) are built the same way, each from a clean build directory for every
# target on the `# hq-idf-targets:` line of the defconfig its CMakeLists.txt
# sets as HQ_DEFCONFIG, and the `idf.py size` total of each image is printed.
# Without ESP-IDF each is reported as skipped.
#
#   2. Negative: every defconfig in tests/config_negative/ must FAIL the
#      configuration step, and the error output must contain every token
#      declared on its `# expect:` lines — normally the offending symbol and
#      the dependency it is missing. These are the forbidden combinations
#      (two integrations, MQTT without network, the network without a backend,
#      the ESP-only Ethernet backend on a POSIX profile,
#      provisioning without the Wi-Fi network backend, an integration without
#      MQTT, a lifecycle gate without the component it waits for); see
#      tests/config_negative/README.md.
#
# Before either group, the dependency graph is checked with
# `tools/check_deps.py --strict` (see below): the layer matrix in
# tools/layers.yml is the target state of the migration, so the dependency
# direction is a gate of its own and not an outcome of the build.
#
# The configuration validation itself lives in scripts/validate_config.py, which
# cmake/configure.cmake runs before the configuration is generated, and in the
# per-component CMakeLists.txt checks: an inconsistent configuration fails at
# configure time with a message naming the cause, never at link time.
#
# Usage:
#   bash scripts/check_profiles.sh            # all checks
#   IDF_PATH=... bash scripts/check_profiles.sh
#
# Environment:
#   IDF_PATH               — ESP-IDF location; ESP profiles are built only when set
#   IDF_TARGET             — default ESP chip when a profile lists no targets
#                            (default: esp32)
#   HQ_PROFILE_BUILD_DIR   — build directory root (default: <repo>/build_profiles)
#   PYTHON / HQ_PYTHON     — interpreter used for the Kconfig tooling and
#                            tools/check_deps.py (it needs kconfiglib and PyYAML,
#                            both declared in pyproject.toml)
#
# Exit status: 0 when the dependency graph is clean, every profile builds (and
# the *_core_only profiles pass their unit tests) and every negative test is
# rejected, 1 otherwise. Logs stay in the build directory of each profile.

set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

# shellcheck source=profile_targets.sh
. "${SCRIPT_DIR}/profile_targets.sh"

DEFCONFIG_DIR="${PROJECT_DIR}/defconfig"
NEGATIVE_DIR="${PROJECT_DIR}/tests/config_negative"
BUILD_ROOT="${HQ_PROFILE_BUILD_DIR:-${PROJECT_DIR}/build_profiles}"
# idf.py resolves a relative SDKCONFIG path against the project directory.
case "$BUILD_ROOT" in
  /*) ;;
  *) BUILD_ROOT="${PWD}/${BUILD_ROOT}" ;;
esac
ESP_TARGET="${IDF_TARGET:-esp32}"

# Profiles whose tests run in the gate besides the *_core_only ones (basename of
# the defconfig). Each is configured with HQ_BUILD_TESTS=ON like every POSIX
# profile and runs the labels below that exist in its build tree.
TEST_PROFILES="posix_nodered.defconfig escape_room_gateway.defconfig escape_room_node.defconfig escape_room_node_mqtt.defconfig"
TEST_PROFILE_LABELS="unit|escape_room|nodered|domain"

# Projects under examples/escape_room/esp/ built when ESP-IDF is available.
ESCAPE_ROOM_ESP_PROJECTS="node mqtt_node gateway"

# Profiles whose domain components and tests are built with AddressSanitizer
# (HQ_SANITIZE=address) when the host has its runtime. posix_core_only holds no
# entity runtime, so the escape-room MQTT node covers that one.
ASAN_PROFILES="posix_core_only.defconfig escape_room_node_mqtt.defconfig"

PASSED=0
FAILED=0
SKIPPED=0

ok() {
  printf '  [ OK ] %s\n' "$1"
  PASSED=$((PASSED + 1))
}

skip() {
  printf '  [SKIP] %s\n' "$1"
  SKIPPED=$((SKIPPED + 1))
}

failed() {
  printf '  [FAIL] %s\n' "$1"
  FAILED=$((FAILED + 1))
}

show_log() {
  printf '         log: %s\n' "$1"
  sed -e 's/^/         | /' "$1" | tail -n 40
}

# --- host environment ------------------------------------------------------
#
# ESP-IDF's export.sh puts its own Python environment first in PATH. That one
# lacks modules the host builds need (mbedtls generates sources with jinja2), so
# POSIX profiles and negative tests are configured and built without it. It stays in PATH when it is
# the only place with the Python modules of the tooling (ESP-IDF containers).
host_path() {
  local entry kept=""
  local IFS=':'
  for entry in $PATH; do
    [ -n "${IDF_PYTHON_ENV_PATH:-}" ] &&
      [ "$entry" = "${IDF_PYTHON_ENV_PATH}/bin" ] && continue
    kept="${kept:+${kept}:}${entry}"
  done
  if PATH="$kept" python3 -c 'import kconfiglib, yaml' >/dev/null 2>&1; then
    printf '%s\n' "$kept"
  else
    printf '%s\n' "$PATH"
  fi
}
# Taken before prepare_idf can source export.sh into this shell.
HOST_PATH="$(host_path)"

# --- Kconfig tooling interpreter -------------------------------------------
#
# The configuration is generated by Python tooling that imports kconfiglib. The
# interpreter is resolved once here and handed to CMake (-DPYTHON=...), so the
# gate does not depend on which python3 happens to be first in PATH.
python_with_kconfiglib() {
  local candidate
  local PATH="$HOST_PATH"
  for candidate in "${HQ_PYTHON:-}" "${PYTHON:-}" python3 python \
                   "${PROJECT_DIR}/.venv/bin/python"; do
    [ -n "$candidate" ] || continue
    command -v "$candidate" >/dev/null 2>&1 || continue
    if "$candidate" -c 'import kconfiglib' >/dev/null 2>&1; then
      command -v "$candidate"
      return 0
    fi
  done
  return 1
}

HQ_PYTHON="$(python_with_kconfiglib)" || {
  printf 'error: no Python interpreter with kconfiglib found.\n' >&2
  printf '       install it with: python3 -m pip install kconfiglib\n' >&2
  printf '       or point the gate at one: HQ_PYTHON=/path/to/python3 bash %s\n' \
    "scripts/check_profiles.sh" >&2
  exit 1
}

# --- helpers ---------------------------------------------------------------

# ESP-IDF must be usable as a command: `IDF_PATH` may be exported without
# `export.sh` having been sourced in this shell, so the environment is activated
# once, lazily, before the first ESP profile build.
prepare_idf() {
  [ -n "${IDF_PATH:-}" ] || return 0
  command -v idf.py >/dev/null 2>&1 && return 0
  if [ -f "${IDF_PATH}/export.sh" ]; then
    # shellcheck disable=SC1090,SC1091
    . "${IDF_PATH}/export.sh" >/dev/null 2>&1 || true
  fi
  command -v idf.py >/dev/null 2>&1
}

defconfig_platform() {
  if grep -q '^CONFIG_HQ_PLATFORM_ESP=y' "$1"; then
    printf 'esp\n'
  else
    printf 'posix\n'
  fi
}

build_dir_for() {
  local defconfig=$1 target=${2:-}
  local name
  name="$(basename "$defconfig" .defconfig)"
  if [ -n "$target" ]; then
    name="${name}_${target}"
  fi
  printf '%s/%s\n' "$BUILD_ROOT" "$name"
}

# --- dependency architecture check -----------------------------------------

# tools/check_deps.py reads the declared dependencies (REQUIRES /
# PRIV_REQUIRES, target_link_libraries) and the #include directives of every
# component and compares the resulting graph with the layer matrix in
# tools/layers.yml. It runs in --strict mode, i.e. in blocking mode: a cycle,
# an #include of a component that is not declared as a dependency, or a
# dependency the matrix forbids (a lower layer including a higher one) fails
# the gate.
#
# The matrix describes the target state of the migration, so this is the check
# that keeps the dependency direction downward-only regardless of which
# profile is built - M2 exit criterion of docs/archive/MIGRATION_PLAN.md: "zero
# cycles, zero matrix violations, zero #include outside REQUIRES".
check_dependency_graph() {
  local log="${BUILD_ROOT}/check_deps.log"
  printf 'Dependency graph (tools/check_deps.py --strict):\n'
  mkdir -p "$BUILD_ROOT"

  if "$HQ_PYTHON" "${PROJECT_DIR}/tools/check_deps.py" --strict >"$log" 2>&1; then
    ok "no cycles, no undeclared includes, no layer violations"
  else
    failed "dependency violations (tools/check_deps.py --strict)"
    show_log "$log"
  fi
}

# --- positive checks -------------------------------------------------------

# The *_core_only profiles are the reference "core only" images: they must not
# only build, they must also run the unit tests of the components they ship
# (hq_osal, hq_hal, hq_app_services, platform). A profile that enables no other
# component has no other tests, so `ctest -L unit` on that build tree is
# exactly the core test set.
run_core_tests() {
  local defconfig=$1 build_dir=$2
  local log="${build_dir}.log"

  case "$(basename "$defconfig")" in
    *_core_only.defconfig) ;;
    *) return 0 ;;
  esac

  if ctest --test-dir "$build_dir" -L unit --output-on-failure >>"$log" 2>&1; then
    ok "core tests $(basename "$defconfig")"
  else
    failed "core tests $(basename "$defconfig")"
    show_log "$log"
  fi
}

# True when the host toolchain can build and run an AddressSanitizer program.
asan_available() {
  local probe="${BUILD_ROOT}/asan_probe"
  mkdir -p "$BUILD_ROOT"
  printf 'int main(void) { return 0; }\n' |
    "${CC:-cc}" -fsanitize=address -x c - -o "$probe" >/dev/null 2>&1 &&
    "$probe" >/dev/null 2>&1
}

build_posix_profile() {
  local defconfig=$1
  local build_dir log
  local sanitize=""
  local caller_path="$PATH"
  local PATH="$HOST_PATH"
  build_dir="$(build_dir_for "$defconfig")"
  log="${build_dir}.log"

  rm -rf "$build_dir"
  mkdir -p "$BUILD_ROOT"

  case " $ASAN_PROFILES " in
    *" $(basename "$defconfig") "*)
      if asan_available; then
        sanitize="address"
      else
        skip "AddressSanitizer for $(basename "$defconfig") (no runtime)"
      fi
      ;;
  esac

  if ! cmake -S "$PROJECT_DIR" -B "$build_dir" \
      -DHQ_DEFCONFIG="$defconfig" \
      -DHQ_BUILD_TESTS=ON \
      -DHQ_BUILD_EXAMPLES=ON \
      -DHQ_SANITIZE="$sanitize" \
      -DPYTHON="$HQ_PYTHON" >"$log" 2>&1; then
    failed "configure $(basename "$defconfig")"
    show_log "$log"
    return 1
  fi

  if ! cmake --build "$build_dir" --parallel "$(nproc 2>/dev/null || echo 4)" \
      >>"$log" 2>&1; then
    failed "build $(basename "$defconfig")"
    show_log "$log"
    return 1
  fi

  ok "posix profile $(basename "$defconfig")"
  # The tests keep the caller's PATH: tools_tests runs idf.py when IDF_PATH is
  # set, which needs the ESP-IDF Python.
  PATH="$caller_path" run_core_tests "$defconfig" "$build_dir"
  PATH="$caller_path" run_escape_room_tests "$defconfig" "$build_dir"
}

# The profiles listed in TEST_PROFILES run their tests here, in the gate: a
# profile that only builds can still ship a test that fails in that
# configuration (message sizes, optional components).
run_escape_room_tests() {
  local defconfig=$1 build_dir=$2
  local log="${build_dir}.log"
  local name
  name="$(basename "$defconfig")"

  local labels="$TEST_PROFILE_LABELS"

  case " $TEST_PROFILES " in
    *" $name "*) ;;
    *)
      # The full host image keeps its end-to-end escape-room test only.
      [ "$name" = "posix.defconfig" ] || return 0
      labels="escape_room"
      ;;
  esac

  if ctest --test-dir "$build_dir" -L "$labels" \
      --output-on-failure >>"$log" 2>&1; then
    ok "profile tests $name ($(grep -E 'tests passed' "$log" | tail -n 1))"
  else
    failed "profile tests $name"
    show_log "$log"
  fi
}

build_esp_profile() {
  local defconfig=$1 target=$2
  local build_dir log
  build_dir="$(build_dir_for "$defconfig" "$target")"
  log="${build_dir}.log"

  rm -rf "$build_dir"
  mkdir -p "$BUILD_ROOT"

  # The root project builds every component enabled in the configuration; each
  # profile and target gets its own build directory and sdkconfig, so one
  # ESP-IDF configuration cannot leak into another and the checked-in sdkconfig
  # of a developer's tree is never touched.
  #
  # HQ_DEFCONFIG is passed through the environment because idf.py accepts only
  # one -D cache entry; IDF_TARGET is pinned so a stale local sdkconfig cannot
  # change the target of the check.
  if ! HQ_DEFCONFIG="$defconfig" IDF_TARGET="$target" \
      idf.py -C "$PROJECT_DIR" -B "$build_dir" \
        -D SDKCONFIG="$build_dir/sdkconfig" \
        build >"$log" 2>&1; then
    failed "build $(basename "$defconfig") (target $target)"
    show_log "$log"
    return 1
  fi

  ok "esp profile $(basename "$defconfig") (target $target)"
}

check_profiles() {
  local defconfig platform targets target
  printf 'Profiles (%s):\n' "${DEFCONFIG_DIR#"${PROJECT_DIR}/"}"

  for defconfig in "$DEFCONFIG_DIR"/*.defconfig; do
    [ -e "$defconfig" ] || { failed "no defconfig found in ${DEFCONFIG_DIR}"; return; }
    platform="$(defconfig_platform "$defconfig")"
    case "$platform" in
      esp)
        targets="$(profile_idf_targets "$defconfig")"
        if [ -z "${IDF_PATH:-}" ]; then
          while IFS= read -r target; do
            [ -n "$target" ] || continue
            skip "$(basename "$defconfig") (target $target; IDF_PATH is not set)"
          done <<< "$targets"
          continue
        fi
        if ! prepare_idf; then
          failed "$(basename "$defconfig") (idf.py is not available; source \$IDF_PATH/export.sh)"
          continue
        fi
        while IFS= read -r target; do
          [ -n "$target" ] || continue
          build_esp_profile "$defconfig" "$target"
        done <<< "$targets"
        ;;
      *)
        build_posix_profile "$defconfig"
        ;;
    esac
  done
}

# --- example projects ------------------------------------------------------

# examples/core_cli is the reference core-only example: OSAL, storage and
# hq_cmd, no network. It has two targets that must both stay green:
#
#   * POSIX - built by the posix_core_only profile (the profile builds with
#     HQ_BUILD_EXAMPLES=ON) and covered by its `core_cli_smoke_test`, which
#     feeds commands through stdin and checks the output;
#   * ESP   - a standalone ESP-IDF project (examples/core_cli/esp) that pins
#     defconfig/esp_core_only.defconfig, built here when ESP-IDF is available.
check_core_cli_example() {
  local defconfig="${DEFCONFIG_DIR}/posix_core_only.defconfig"
  local build_dir log esp_build
  build_dir="$(build_dir_for "$defconfig")"

  printf 'Example examples/core_cli:\n'

  if [ -x "${build_dir}/examples/bin/core_cli" ]; then
    ok "core_cli POSIX binary (posix_core_only)"
  else
    failed "core_cli POSIX binary was not built by posix_core_only"
  fi

  if [ -z "${IDF_PATH:-}" ]; then
    skip "core_cli ESP (IDF_PATH is not set)"
    return
  fi
  if ! prepare_idf; then
    failed "core_cli ESP (idf.py is not available; source \$IDF_PATH/export.sh)"
    return
  fi

  esp_build="${BUILD_ROOT}/example_core_cli_esp"
  log="${esp_build}.log"
  rm -rf "$esp_build"
  mkdir -p "$BUILD_ROOT"

  if IDF_TARGET="$ESP_TARGET" \
      idf.py -C "${PROJECT_DIR}/examples/core_cli/esp" -B "$esp_build" \
        -D SDKCONFIG="$esp_build/sdkconfig" \
        build >"$log" 2>&1; then
    ok "core_cli ESP project (esp_core_only)"
  else
    failed "core_cli ESP project"
    show_log "$log"
  fi
}

# Builds one escape-room project for one target and prints the image size. The
# SDKCONFIG lives in the build directory, so set-target leaves the sdkconfig of
# a developer's project directory alone. IDF_TARGET is pinned to the same
# target: idf.py rejects a different value exported by the caller.
build_escape_room_project() {
  local project=$1 target=$2
  local source_dir="${PROJECT_DIR}/examples/escape_room/esp/${project}"
  local build_dir="${BUILD_ROOT}/example_escape_room_${project}_${target}"
  local log="${build_dir}.log"
  local size_log="${build_dir}.size.log"
  local label="escape_room ${project} (target ${target})"
  local total

  rm -rf "$build_dir"
  mkdir -p "$BUILD_ROOT"

  if ! IDF_TARGET="$target" \
      idf.py -C "$source_dir" -B "$build_dir" \
        -D SDKCONFIG="$build_dir/sdkconfig" \
        set-target "$target" build >"$log" 2>&1; then
    failed "$label"
    show_log "$log"
    return 1
  fi

  if ! IDF_TARGET="$target" \
      idf.py -C "$source_dir" -B "$build_dir" \
        -D SDKCONFIG="$build_dir/sdkconfig" \
        size >"$size_log" 2>&1; then
    failed "$label: idf.py size"
    show_log "$size_log"
    return 1
  fi

  total="$(sed -n 's/.*Total image size: *\([0-9][0-9]*\).*/\1/p' "$size_log" |
    tail -n 1)"
  if [ -z "$total" ]; then
    failed "$label: idf.py size printed no total image size"
    show_log "$size_log"
    return 1
  fi

  ok "$label, total image size ${total} bytes"
}

check_escape_room_projects() {
  local project source_dir defconfig targets target
  printf 'Escape-room ESP projects (examples/escape_room/esp):\n'

  for project in $ESCAPE_ROOM_ESP_PROJECTS; do
    source_dir="${PROJECT_DIR}/examples/escape_room/esp/${project}"
    defconfig="$(project_defconfig "$source_dir" "$PROJECT_DIR")" &&
      targets="$(profile_idf_targets "$defconfig")" || {
      failed "escape_room ${project}: no HQ_DEFCONFIG found in its CMakeLists.txt"
      continue
    }

    while IFS= read -r target; do
      [ -n "$target" ] || continue
      if [ -z "${IDF_PATH:-}" ]; then
        skip "escape_room ${project} (target ${target}; IDF_PATH is not set)"
      elif ! prepare_idf; then
        failed "escape_room ${project} (idf.py is not available; source \$IDF_PATH/export.sh)"
      else
        build_escape_room_project "$project" "$target"
      fi
    done <<< "$targets"
  done
}

# --- negative checks -------------------------------------------------------

negative_expectations() {
  sed -n 's/^# expect: *//p' "$1" | sed -e 's/[[:space:]]*$//'
}

check_negative_configs() {
  local defconfig name build_dir log token expectations
  local missing
  local PATH="$HOST_PATH"
  printf 'Negative configuration tests (%s):\n' \
    "${NEGATIVE_DIR#"${PROJECT_DIR}/"}"

  for defconfig in "$NEGATIVE_DIR"/*.defconfig; do
    [ -e "$defconfig" ] || { failed "no negative defconfig found in ${NEGATIVE_DIR}"; return; }
    name="$(basename "$defconfig" .defconfig)"
    build_dir="${BUILD_ROOT}/negative_${name}"
    log="${build_dir}.log"
    mkdir -p "$BUILD_ROOT"
    rm -rf "$build_dir"

    expectations="$(negative_expectations "$defconfig")"
    if [ -z "$expectations" ]; then
      failed "$name declares no '# expect:' message"
      continue
    fi

    if cmake -S "$PROJECT_DIR" -B "$build_dir" \
        -DHQ_DEFCONFIG="$defconfig" \
        -DPYTHON="$HQ_PYTHON" >"$log" 2>&1; then
      failed "$name configured successfully, but the combination is forbidden"
      show_log "$log"
      continue
    fi

    missing=()
    while IFS= read -r token; do
      [ -n "$token" ] || continue
      grep -qF -- "$token" "$log" || missing+=("$token")
    done <<< "$expectations"

    if [ ${#missing[@]} -gt 0 ]; then
      failed "$name failed without naming the cause (missing: ${missing[*]})"
      show_log "$log"
      continue
    fi

    ok "negative test $name rejected with the expected message"
  done
}

# --- main ------------------------------------------------------------------

printf 'hq_platform configuration gate\n'
printf '  project:    %s\n' "$PROJECT_DIR"
printf '  build root: %s\n' "$BUILD_ROOT"
printf '  python:     %s\n' "$HQ_PYTHON"
printf '  esp-idf:    %s\n' "${IDF_PATH:-<not set - ESP profiles skipped>}"

check_dependency_graph
check_profiles
check_core_cli_example
check_escape_room_projects
check_negative_configs

printf '\n%d passed, %d failed, %d skipped\n' "$PASSED" "$FAILED" "$SKIPPED"

if [ "$FAILED" -ne 0 ]; then
  exit 1
fi
exit 0
