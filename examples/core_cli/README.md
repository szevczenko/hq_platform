# core_cli — the smallest complete hq_platform example

`examples/core_cli` is the reference "core only" application. It builds the
platform core and nothing else:

| Component | Role in the example |
| --------- | ------------------- |
| `hq_osal` | task/time abstraction, LittleFS mount backend |
| `hq_storage` | storage service mounted over OSAL |
| `hq_cmd` | diagnostic CLI with the core commands (`hello`, `fs`, …) |

There is **no network**: no Wi-Fi, no Mongoose, no MQTT and no integration.
The command set therefore comes from `CONFIG_HQ_CMD` alone (the core commands);
the `wifi`, `mqtt` and `tb` commands are neither compiled nor registered.

The example profile is `core_only`:

* `defconfig/posix_core_only.defconfig` — POSIX host build;
* `defconfig/esp_core_only.defconfig` — ESP-IDF build.

The same `core_cli.c` is used by both targets. On top of the built-in core
commands the example registers three commands of its own:

| Command | Meaning |
| ------- | ------- |
| `status` | print the image type, OSAL uptime and storage state |
| `echo <text>` | echo the provided text |
| `exit` | stop the CLI and return from `main` / `app_main` |

## POSIX

```bash
cd /home/dima/projects/hq_workspace/hq_platform
cmake -B build_core -DHQ_DEFCONFIG=defconfig/posix_core_only.defconfig \
      -DHQ_BUILD_TESTS=ON -DHQ_BUILD_EXAMPLES=ON
cmake --build build_core
./build_core/examples/bin/core_cli
```

The binary is written to `build_core/examples/bin/core_cli` because the target
name matches the example directory.

Interactive session:

```text
$ ./build_core/examples/bin/core_cli

=============================================
              hq_platform core_cli
=============================================
core only: osal, storage, hq_cmd; no network

core_cli: storage mounted at /
Type 'help' to list commands, 'exit' to quit.
hq> hello
Hello World!
hq> status
core_cli: osal + storage + hq_cmd, network disabled
uptime: 12345 ms
storage: mounted
hq> exit
core_cli: shutting down
hq> core_cli stopped.
```

Notes:

* The POSIX storage backend uses the LittleFS image
  `/tmp/hq_core_cli_littlefs.img`. The first run mounts nothing, formats the
  image and retries; the only visible difference is one
  `core_cli: storage failure (-2)` line before `storage mounted at /`.
  Later runs mount the existing image and create nothing.
* When stdin is not a TTY the example leaves the terminal settings alone, so it
  can be driven from a script:

  ```bash
  printf 'hello\nstatus\nexit\n' | ./build_core/examples/bin/core_cli
  ```

The same run is the `core_cli_smoke_test` CTest test (`ctest -L unit` in a
build configured with `HQ_BUILD_TESTS=ON`).

## ESP

The ESP-IDF project lives in `examples/core_cli/esp` and pins
`defconfig/esp_core_only.defconfig`. It uses a custom partition table with a
`storage` LittleFS data partition.

```bash
source /home/dima/projects/esp-idf/export.sh
cd /home/dima/projects/hq_workspace/hq_platform/examples/core_cli/esp
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

Expected monitor output (after reset):

```text
=============================================
              hq_platform core_cli
=============================================
core only: osal, storage, hq_cmd; no network

core_cli: storage failure (-2)
core_cli: storage mounted at /littlefs
Type 'help' to list commands, 'exit' to quit.
hq> hello
Hello World!
hq> status
core_cli: osal + storage + hq_cmd, network disabled
uptime: 1234 ms
storage: mounted
hq> exit
core_cli: shutting down
hq> core_cli stopped.
```

The first boot formats the `storage` partition (`storage failure (-2)` is the
expected "not formatted yet" mount attempt); subsequent boots mount it
directly.

## Continuous integration

`scripts/check_profiles.sh` covers the example on both targets:

* the `posix_core_only` profile builds it (examples are enabled in the profile
  build) and runs its smoke test with the core unit tests;
* the standalone ESP-IDF project is built when `IDF_PATH` is set.
