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

and may add its own targets. A component is built only when its symbol is
enabled, exactly like a platform component. ESP-IDF builds use the product's
own project `CMakeLists.txt` and `hq_components_esp_dirs()` as in
`examples/esp/external_consumer_demo`; the root-project hook above is
host-only.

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
