# hq_cmd — configuration-driven command line

`hq_cmd` (`src/tools/hq_cmd`) is the embedded command line interface of the platform.
It is a **diagnostic/developer tool**, not a product feature: an image that is
shipped to the field carries no shell. The component is therefore gated by an
optional Kconfig symbol, `HQ_CMD`, which is **disabled by default** and enabled
only by the test/diagnostic profiles and by the examples:

| Profile | `CONFIG_HQ_CMD` | Commands |
|---------|-----------------|----------|
| `defconfig/posix.defconfig` | `y` | core + everything the profile enables (`hq_wifi`, `hq_mqtt`, `hq_thingsboard`) |
| `defconfig/posix_minimal.defconfig` | `y` | core + `hq_wifi`, `hq_mqtt`, `hq_thingsboard` |
| `defconfig/posix_provisioning.defconfig` | `y` | core + `hq_wifi`, `hq_mqtt`, `hq_thingsboard` |
| `defconfig/posix_core_only.defconfig`, `defconfig/esp_core_only.defconfig` | `y` | core only (no module is enabled) |
| `defconfig/esp.defconfig`, `defconfig/esp_provisioning.defconfig` | `y` | core + everything the profile enables |
| `defconfig/posix_no_net.defconfig` | `n` (default) | image without a shell |

## Design

`hq_cmd` is split into an engine and a set of *command providers*:

```
src/tools/hq_cmd/
├── hq_cmd_core.c        # engine: CLI instance, input task, print, tokenizer
├── hq_cmd_registry.c    # the provider table (see below)
├── include/hq_cmd.h     # public API: hq_cmd_init(), hq_cmd_register(), ...
├── commands/
│   ├── hq_cmd_hello.c   # core command
│   ├── hq_cmd_fs.c      # core command (mount/ls/stat/...)
│   ├── hq_cmd_wifi.c    # module command (CONFIG_HQ_WIFI)
│   ├── hq_cmd_mqtt.c    # module command (CONFIG_HQ_MQTT)
│   └── hq_cmd_tb.c      # module command (CONFIG_HQ_THINGSBOARD)
└── platforms/{posix,esp}/hq_cmd_platform.c
```

The engine depends on the platform core (`hq_osal`) only. It knows no product
command and no module.

The integration command provider (`commands/hq_cmd_tb.c`) speaks only the
integration contract `hq_integration.h` (`init`, `publish_state`, `on_command`,
`status`); it includes no `tb_*.h` header. The ThingsBoard component implements
the contract, so the same provider follows the profile that selects another
integration (Home Assistant, Node-RED) later. See
`src/integrations/hq_integration/include/hq_integration.h`.

## Registration mechanism

**Chosen mechanism: an explicit, configuration-gated provider table.**
Every provider exposes exactly one registration entry point
(`hq_cmd_hello_register()`, `hq_cmd_wifi_register()`, ...). The table in
`src/tools/hq_cmd/hq_cmd_registry.c` lists the providers and is compiled together
with the configuration:

```c
void hq_cmd_register_builtin_commands(void)
{
	hq_cmd_hello_register();     /* core: always present */
	hq_cmd_fs_register();        /* core: always present */

#if CONFIG_HQ_WIFI
	hq_cmd_wifi_register();      /* module command */
#endif
#if CONFIG_HQ_MQTT
	hq_cmd_mqtt_register();
#endif
#if CONFIG_HQ_THINGSBOARD
	hq_cmd_tb_register();
#endif
#if CONFIG_HQ_CAN
	hq_cmd_can_register();
#endif
}
```

The same `CONFIG_*` symbol controls the source list and the dependency list of
the component in `src/tools/hq_cmd/CMakeLists.txt`:

```cmake
if(CONFIG_HQ_WIFI)
  list(APPEND CMD_COMMAND_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/commands/hq_cmd_wifi.c)
  list(APPEND CMD_DEPENDENCIES hq_wifi)
endif()
```

Consequences:

* **The command set depends solely on the defconfig.** `CONFIG_HQ_CMD` turns
  the CLI on, each module symbol turns its commands on. A module command is
  neither compiled nor registered nor linked into an image whose defconfig
  disables the module, so a `core_only` image contains the core commands only.
* **There is no hard `REQUIRES` on `hq_wifi`, `hq_mongoose` or `hq_thingsboard`.** The
  dependency list of `hq_cmd` is assembled from the enabled modules; with
  `HQ_CMD=y` and every module disabled the component links `hq_osal` alone.
* **The component graph stays acyclic.** The dependency always points from the
  tool down to the module (`hq_cmd` → `hq_wifi`/`hq_mqtt`/`hq_thingsboard`/`hq_can`), never the
  other way round: no module includes a `hq_cmd` header. This is why the
  provider files live in `src/tools/hq_cmd/commands/` and not inside the modules.
  `tools/layers.yml` documents the rule (`tools` may depend on every layer
  below it; no layer depends on `tools`), and `tools/check_deps.py` enforces it.
* **An inconsistent configuration fails at configure time.** `hq_cmd` is
  registered only when `CONFIG_HQ_CMD` is enabled, so a project that requests
  the component explicitly fails while configuring, never while linking (the
  root ESP-IDF project, which builds the `hq_cmd` demo, rejects a profile with
  `CONFIG_HQ_CMD=n` in `main/CMakeLists.txt`).

Why not a linker section (the other option offered by the migration plan): a
section table would register commands implicitly, but the objects would still
have to be pulled out of the static libraries (`--whole-archive` / `WHOLE_ARCHIVE`),
which drags a whole module into every image that enables its commands. The
explicit table keeps the link closure minimal and lets a profile describe the
command set with the same symbols that describe the component set.

Why not `hq_cmd_register()` called from the module init (the third option): it
would make every module depend on the tool (`wifi` → `hq_cmd`) while the tool
already depends on the modules (`hq_cmd` → `hq_wifi`), i.e. a dependency cycle,
which the layer matrix forbids. It would also tie the presence of a command to
an application calling `wifi_mgmt_init()` / `mqtt_app_init()` /
`tb_client_*()`: an image that enables a module but never initialises it (the
CLI demo is exactly that image) would silently lose the command. With the
table, the command set is a property of the configuration only.

## Adding a command

1. Create `src/tools/hq_cmd/commands/hq_cmd_<name>.c` with
   `void hq_cmd_<name>_register(void)` that adds its `hq_cmd_binding_t`
   binding(s) with `hq_cmd_register()` and prints through `hq_cmd_print()`.
2. Core command (OSAL only): add the file to `CMD_COMMAND_SOURCES` in
   `src/tools/hq_cmd/CMakeLists.txt` and call the entry point unconditionally from
   `hq_cmd_register_builtin_commands()`.
3. Module command: add the file to `CMD_COMMAND_SOURCES` *and* the module to
   `CMD_DEPENDENCIES` inside the `if(CONFIG_HQ_<MODULE>)` block, and call the
   entry point under the same `#if` in `hq_cmd_registry.c`.

Applications and modules that need a command at run time do not touch the
table: they call `hq_cmd_register()` themselves after `hq_cmd_init()` created
the CLI (see `examples/common/cmd_demo.c`).

## Verifying the configuration

```bash
# core only: only the core commands exist
cmake -B build_core -DHQ_DEFCONFIG=defconfig/posix_core_only.defconfig \
      -DHQ_BUILD_EXAMPLES=ON
cmake --build build_core
./build_core/examples/cmd_demo        # help -> hello, mount, ls, ... (no wifi/mqtt/tb)

# full profile: the module commands are back
cmake -B build_full -DHQ_DEFCONFIG=defconfig/posix.defconfig -DHQ_BUILD_EXAMPLES=ON
cmake --build build_full
./build_full/examples/cmd_demo        # help -> ... wifi, mqtt, tb

# architecture check
python3 tools/check_deps.py --strict  # no violation for hq_cmd
```

## CAN commands

With `CONFIG_HQ_CAN=y` hq_cmd registers `can` (`commands/hq_cmd_can.c`). It
works on the `hq_can` instance that is running on a controller
(`hq_can_find()`); it never starts or owns one. `<bus>` is the controller
index; identifiers and bytes are hexadecimal, the dump duration is decimal.

| Command | Effect |
| ------- | ------ |
| `can status [bus]` | health, bus state, error counters, frame counters, recovery attempts |
| `can send <bus> <id> [-e] [byte ...]` | transmit one frame (29-bit when the id is above 7FF or `-e` is given; up to 8 bytes) |
| `can dump <bus> [ms]` | print received frames for `ms` milliseconds (decimal, default 1000, at most 60000; at most 32 frames shown; one dump at a time) |
