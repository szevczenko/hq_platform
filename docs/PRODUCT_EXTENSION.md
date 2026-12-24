# Product extension point

A product lives in its own repository and uses hq_platform without editing it
(ARCH-32). Three pieces cooperate; all are optional and inert when unused.

## 1. Product Kconfig

Pass `-DHQ_PRODUCT_DIR=<dir>` to CMake. `<dir>/Kconfig` is read by the root
`Kconfig` (`osource "$(HQ_PRODUCT_DIR)/Kconfig"`), so product symbols may
`depends on` platform symbols and the platform validation
(`scripts/validate_config.py`, genconfig) covers them. They appear in
`hq_config.h` and the generated CMake fragment like any platform symbol. The
variable is exported to the Kconfig tools by `cmake/configure.cmake`; running
`scripts/validate_config.py` or `menuconfig` by hand needs
`HQ_PRODUCT_DIR` in the environment.

## 2. Product components

If `<dir>/CMakeLists.txt` exists, the root project includes it after `src/`
(POSIX/host builds). It registers components with the platform registry:

```cmake
hq_register_component(my_product
  DIR ${CMAKE_CURRENT_LIST_DIR}/components/my_product   # absolute path
  SYMBOL MY_PRODUCT)                                    # symbol from the product Kconfig
```

and may add its own targets in a host build. A component is built only when its
symbol is enabled, exactly like a platform component.

An ESP-IDF product project uses `cmake/hq_product_esp.cmake` instead of
repeating the configuration and registry includes:

```cmake
set(HQ_REPO_ROOT "/path/to/hq_platform")
set(HQ_PRODUCT_DIR "/path/to/my_product")
set(HQ_DEFCONFIG "${HQ_PRODUCT_DIR}/esp.defconfig")

include("${HQ_REPO_ROOT}/cmake/hq_product_esp.cmake")
set(EXTRA_COMPONENT_DIRS ${HQ_COMPONENT_DIRS})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(my_product)
```

The hook runs the configuration with `HQ_PRODUCT_DIR`, loads the ESP helpers and
platform registry, and includes `<dir>/CMakeLists.txt` when present. It returns
all enabled platform and product component directories in `HQ_COMPONENT_DIRS`.
The product file is included before `project()`, so there it registers
components; their targets remain in the component directories. `HQ_PRODUCT_DIR`
is optional for platform-only consumers, as in
`examples/esp/external_consumer_demo`.

`HQ_REPO_ROOT` and `HQ_DEFCONFIG` are required. To return only a requested
subset instead of every enabled component, set `HQ_COMPONENTS` to a CMake list
before including the hook:

```cmake
set(HQ_COMPONENTS hq_osal my_product)
```

The hook forwards this list to `hq_components_esp_dirs(... COMPONENTS ...)`;
every named component must be registered and enabled by the configuration. The
external consumer demo uses this input to retain its original seven-component
selection. Repeated includes of the hook are ignored.

## 3. Dependency check over platform plus product

```sh
python3 tools/check_deps.py --strict \
    --extra-src ../my_product/components \
    --extra-layers ../my_product/layers.yml
```

The product layer file adds layers and places its components
(`product: {allowed: [core, hal, io, domain, connectivity, fieldbus, integrations]}`);
it may not redefine a platform layer or re-place a platform component. Platform
layers never list the product layer, so a platform component depending on a
product component is reported as a layer violation.

`tests/tools/test_product_extension.py` builds such a product in a temporary
directory (Kconfig symbol, component, build, check_deps) to pin the contract.
