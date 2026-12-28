# Build Scripts

This directory contains automated build scripts for the HQ Platform project.

## Scripts

### check_profiles.sh

**Purpose:** Configuration gate — the dependency graph must be clean, every
profile must build, the core-only profiles must pass their tests and every
forbidden combination must be rejected.

```bash
bash scripts/check_profiles.sh
IDF_PATH=/path/to/esp-idf bash scripts/check_profiles.sh   # also builds ESP profiles
```

- Runs `tools/check_deps.py --strict`: a dependency cycle, an `#include` of a
  component that is not declared as a dependency, or a dependency the layer
  matrix in `tools/layers.yml` forbids fails the gate (blocking mode, zero
  violations required — M2 exit criterion of `docs/archive/MIGRATION_PLAN.md`).
- Builds every defconfig in `defconfig/`: POSIX profiles with the host
  toolchain, ESP profiles with ESP-IDF only when `IDF_PATH` is set (otherwise
  they are reported as skipped, never as passed).
- An ESP defconfig can list several targets on a comment line:

  ```text
  # hq-idf-targets: esp32 esp32s3 esp32c6
  ```

  The profile is built once per listed target, with independent build directories
  and logs named `build_profiles/<profile>_<target>` and
  `build_profiles/<profile>_<target>.log`. Without this comment, the profile uses
  `IDF_TARGET`, defaulting to `esp32`. An explicit target list takes precedence
  over `IDF_TARGET`.
- Builds the escape-room ESP projects `examples/escape_room/esp/node`,
  `mqtt_node` and `gateway` when `IDF_PATH` is set (otherwise each is reported
  as skipped). The targets are the `# hq-idf-targets:` line of the defconfig
  that the project's `CMakeLists.txt` sets as `HQ_DEFCONFIG`
  (`escape_room_node_esp`, `escape_room_node_mqtt_esp`,
  `escape_room_gateway_esp`), with the same fallback as for profiles. Each
  target is built from a clean directory with
  `idf.py -B <dir> set-target <target> build`, `SDKCONFIG` inside that
  directory, and the `idf.py size` total image size is printed. Directories and
  logs are `build_profiles/example_escape_room_<project>_<target>[.log]`.
- Runs the unit tests (`ctest -L unit`) of the `*_core_only` profiles after
  their build — the core platform with no connectivity stack is the reference
  image of the M2 exit criterion, and the profile's test tree is its complete
  test set (platform core, domain logic, `core_cli` smoke test, the pure-logic
  Home Assistant discovery test and the `hq_cmd` self-test).
- Runs the tests (`ctest -L "unit|escape_room|nodered|domain"`) of the profiles
  listed in the `TEST_PROFILES` variable at the top of the script
  (`posix_nodered`, `escape_room_gateway`, `escape_room_node`,
  `escape_room_node_mqtt`); a failing test fails the profile. To test another
  profile, add its defconfig name to that variable.
- Builds the domain components and their tests of the profiles listed in
  `ASAN_PROFILES` with `-DHQ_SANITIZE=address`; without the AddressSanitizer
  runtime the gate reports that as skipped and builds them without it.
- Runs every defconfig in `tests/config_negative/` through the CMake configure
  step and requires it to fail with the message declared on its `# expect:`
  lines (the offending symbol and the dependency it is missing).
- POSIX profiles and negative tests are configured and built (not tested)
  without the ESP-IDF Python environment in `PATH` (a shell that sourced `export.sh` has it first, and it lacks modules
  the host builds need), unless no other `python3` has `kconfiglib` and `yaml`.
- Build artefacts and logs stay in `build_profiles/` (git-ignored).
- Environment: `IDF_PATH`, `IDF_TARGET` (fallback target, default `esp32`),
  `HQ_PROFILE_BUILD_DIR`, `HQ_PYTHON`/`PYTHON` (the interpreter needs
  `kconfiglib` and `pyyaml`, both declared in `pyproject.toml`).

### image_size_report.sh

**Purpose:** Image size report for the M6 quality gate — the core-only image
versus the smart-home (Wi-Fi) image, plus the delta.

```bash
# Requires a full ESP profile gate first (IDF_PATH must be set):
IDF_PATH=/path/to/esp-idf bash scripts/check_profiles.sh
bash scripts/image_size_report.sh
```

- Reads the `hq_platform.bin` of `esp_core_only` (baseline) and
  `smart_home_wifi` (feature) from their target-specific `build_profiles/`
  directories and prints the byte/KiB sizes and the delta.
- `HQ_PROFILE_BUILD_DIR` points the report at a different build root and
  `IDF_TARGET` selects the target directory suffix (default `esp32`);
  `HQ_SIZE_BASELINE` / `HQ_SIZE_FEATURE` override the two profiles, and
  positional arguments select arbitrary profiles.
- Exits non-zero when an image is missing (the profiles were not built).
- The recorded result is in `docs/archive/MIGRATION_BASELINE.md` (final M6 section).

### validate_config.py

**Purpose:** Reject a defconfig the Kconfig tree cannot satisfy.

`genconfig` silently drops unsatisfiable assignments; this script compares the
values the defconfig requests with the resolved configuration and fails with a
message naming the symbol and the unmet dependency. It is called by
`cmake/configure.cmake`, so an inconsistent configuration fails at configure
time (a `CMake Error`) instead of producing a build without the feature:

```bash
python3 scripts/validate_config.py Kconfig defconfig/posix.defconfig
```

### posix_build.sh

**Purpose:** Build the project for POSIX platforms (Linux/macOS)

**Features:**
- Automatically creates `build_posix` directory
- Configures CMake with POSIX toolchain
- Applies default POSIX defconfig settings
- Enables testing by default (`HQ_BUILD_TESTS=ON`)
- Sets log level to ERROR (3)
- Compiles all source code and generates unified test application

**Usage:**
```bash
./scripts/posix_build.sh
```

**Output:**
- Built libraries: `build_posix/src/hq_osal/libhq_osal.a`, `build_posix/src/hq_mongoose/libhq_mongoose.a`
- Test executable: `build_posix/tests/osal_tests`

**Run tests:**
```bash
./build_posix/tests/osal_tests
```

---

### esp_build.sh

**Purpose:** Build the project for ESP32 using Docker and ESP-IDF v6.0

**Features:**
- Uses official `espressif/idf:v6.0` Docker image
- Hardcoded target: **ESP32**
- Hardcoded IDF version: **6.0**
- Automatic Docker daemon validation
- Mounts project directory read-write into container
- Preserves file ownership (uses host UID)
- Optional `clean` argument to remove build artifacts

**Requirements:**
- Docker installed and running
- At least ~2GB free disk space for the Docker image

**Usage:**
```bash
# Standard build
./scripts/esp_build.sh

# Build with clean (remove old artifacts first)
./scripts/esp_build.sh clean
```

**Build Directory:**
- `build_esp/` - ESP-IDF build directory

**Flash to Device (from Docker):**
Requires the serial port to be passed through:
```bash
docker run --rm \
    -v $PWD:/project \
    -w /project \
    -u $UID \
    -e HOME=/tmp \
    --device /dev/ttyUSB0 \
    espressif/idf:v6.0 \
    idf.py -B build_esp flash
```

Replace `/dev/ttyUSB0` with your actual serial port.

---

### thingboard_firmware_update_test.sh

Purpose: End-to-end firmware update test flow against local ThingsBoard 4.3.

Features:
- Optionally starts the local docker compose stack from docker/thingboard.
- Validates REST API availability with API key authentication.
- Creates or reuses a test device.
- Resolves device access token.
- Generates dummy firmware binary.
- Creates OTA package metadata and uploads package bytes.
- Assigns firmware package to the selected device.
- Builds and runs the firmware update demo application.
- Fetches firmware telemetry and writes run artifacts.

Usage from PowerShell:

```bash
wsl.exe bash -lc "cd /mnt/c/projekty/hq_platform; bash scripts/thingboard_firmware_update_test.sh"
```

Main environment overrides:
- TB_URL (default: http://127.0.0.1:8080)
- TB_API_KEY_FILE (default: docker/thingboard/api_key)
- TB_USERNAME and TB_PASSWORD (optional JWT fallback when API key lacks tenant-admin scope)
- TB_FW_DEVICE_NAME
- TB_FW_TITLE
- TB_FW_VERSION
- TB_FW_SIZE_BYTES
- TB_FW_RUN_SECONDS
- TB_FW_START_STACK (1 to start docker compose, 0 to skip)

Output:
- Root folder: scripts/output/firmware_update
- One timestamped subfolder per run with:
    - run.log
    - demo_runtime.log
    - summary.txt
    - json/*.json snapshots from REST operations

Auth note:
- This script needs tenant-level privileges to create OTA package, upload package data, and assign firmware to device.
- If API key in docker/thingboard/api_key is restricted, set TB_USERNAME and TB_PASSWORD for a tenant admin account.

---

### thingboard_firmware_update_quick.sh

Purpose: Fast repeat run for firmware update validation during development.

What it does:
- Wraps `thingboard_firmware_update_test.sh`.
- Uses faster defaults:
    - `TB_FW_START_STACK=0` (do not restart docker stack)
    - `TB_FW_RUN_SECONDS=20`
    - `TB_FW_SIZE_BYTES=4096`
    - auto-generated unique `TB_FW_VERSION`

Usage from PowerShell:

```bash
wsl.exe bash -lc "cd /mnt/c/projekty/hq_platform; bash scripts/thingboard_firmware_update_quick.sh"
```

Optional override example:

```bash
wsl.exe bash -lc "cd /mnt/c/projekty/hq_platform; TB_FW_RUN_SECONDS=30 TB_FW_START_STACK=1 bash scripts/thingboard_firmware_update_quick.sh"
```

---

### thingboard_reconnect_integration_test.sh

Purpose: Broker-level reconnect integration coverage for stateful ThingsBoard modules.

What it does:
- Builds `tb_reconnect_integration_tests` (POSIX target).
- Starts a local Mosquitto broker container on `localhost:1884`.
- Runs the integration test binary with broker stop/start commands injected via env vars.
- The test drops broker connection during active API operations, reconnects, and verifies callback recovery paths.

Usage:

```bash
bash scripts/thingboard_reconnect_integration_test.sh
```

Main environment overrides:
- `TB_IT_BROKER_IMAGE` (default: `eclipse-mosquitto:2`)
- `TB_IT_BROKER_NAME` (default: `hq_tb_it_mosquitto`)
- `TB_IT_BROKER_PORT` (default: `1884`)
- `TB_IT_BUILD_DIR` (default: `build_posix`)

Notes:
- Requires Docker.
- The script removes its temporary broker container at the end.

---

### validate_broker_integration_tests.sh

**Purpose:** Broker-backed integration gate for the MQTT contract — the
binary-level half of the verification that `ctest` cannot do (it needs real
brokers, TLS endpoints and an unclean client kill).

```bash
bash scripts/generate_mqtt_test_certs.sh          # optional: the gate generates cert/ itself when it is empty (gitignored, test-only keys)
bash scripts/validate_broker_integration_tests.sh build
```

- Configures and builds the POSIX test tree itself, then runs the seven broker
  binaries and validates each run against the expected Unity case count, the
  zero-failure summary, the `OK` verdict and the per-test `PASS` lines.
- Cases and their infrastructure: `mqtt_functional_tests` (TLS broker on
  `127.0.0.1:8883`), `mqtt_will_broker_tests` (plaintext will on `:1887`),
  `hq_homeassistant_will_broker_tests` (HA availability will on `:1888`),
  `hq_homeassistant_broker_tests` (dimmable light on the wire, `:1889`),
  `hq_homeassistant_mtls_broker_tests` (mutual TLS on `:8890` plus a
  hostname-mismatch endpoint on `:8891`), `tb_reconnect_integration_tests`
  (`:1884` with broker stop/start) and `tb_tls_integration_tests` (TLS
  endpoints `:8885`/`:8886`).
- **Never passes silently**: a binary that cannot reach its broker or
  certificates prints the reason and exits `77`, and the harness reports the
  case as `NOT RUN` — it is not counted as a pass. The final summary separates
  `passed`, `failed` and `not-run`.
- The mTLS negative material (a second CA, the client identity it signed and a
  `wronghost.local` server certificate) is generated with `openssl` into the
  gitignored `build/ha_mtls_certs/`; no certificate or key is committed and
  nothing is printed.
- Requires Docker (`eclipse-mosquitto:2`) and `openssl`; `TASK529_BROKER_IMAGE`
  overrides the broker image. Run by `.github/workflows/thingsboard-posix.yml`.

---

### menuconfig.sh

**Purpose:** Open the project Kconfig menu on Linux using Python `kconfiglib`

**Features:**
- Linux-only helper
- Verifies `python3`
- Uses `pipx` when available (install or upgrade `kconfiglib` idempotently)
- Falls back to a local virtual environment (`.venv_menuconfig`) when `pipx` is unavailable
- Installs/updates `kconfiglib` in the selected environment
- Launches the `menuconfig` frontend from that environment
- Writes the configuration to `.config` by default

**Usage:**
```bash
./scripts/menuconfig.sh
```

**Requirements:**
- Linux
- Python 3
- Either `pipx` or Python `venv` support
- Terminal with `curses` support

---

## Configuration

### Log Level
Default log level is set to **ERROR (3)** in both scripts to reduce console output during builds.

To change log levels:
- Modify `CONFIG_OSAL_LOG_LEVEL` in `posix_build.sh`
- Modify `Kconfig` for ESP builds or pass via `idf.py` menuconfig

### Parallelization
Both scripts use all available CPU cores for faster compilation:
- POSIX: `cmake --build . --parallel $(nproc)`
- ESP: Docker uses single core by default (can be customized)

---

## Troubleshooting

### POSIX Build Issues
- **CMake not found:** Install CMake: `apt install cmake` (Ubuntu/Debian) or `brew install cmake` (macOS)
- **Compiler not found:** Install build tools: `apt install build-essential` (Ubuntu/Debian)
- **Permission denied:** Ensure script is executable: `chmod +x scripts/*.sh`
- **menuconfig.sh fails before launch:** Install pip: `sudo apt install python3-pip`
- **kconfiglib install path not found:** Add the user Python bin directory to `PATH` or rerun from the same shell after installation

### ESP Build Issues
- **Docker not found:** Install Docker from https://docs.docker.com/install/
- **Docker daemon not running:** Start Docker service
- **Permission denied on Docker:** Add user to docker group: `sudo usermod -aG docker $USER`
- **Image pull timeout:** Retry the script (images are cached after first pull)
- **Firmware update script fails at API call:** Verify ThingsBoard stack is running and API key in `docker/thingboard/api_key` is valid

---

## Environment

### POSIX
- CMake 3.10+
- GCC/Clang C compiler
- POSIX-compatible system (Linux, macOS)

### menuconfig
- Linux
- Python 3
- `python3-pip`
- `kconfiglib` from PyPI

### ESP32
- Docker Engine 19.03+
- espressif/idf:v6.0 image (auto-pulled on first run)
