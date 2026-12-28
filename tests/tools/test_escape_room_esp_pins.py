"""Default GPIOs of the escape-room ESP projects, per target."""

import shutil
import subprocess
from pathlib import Path

import pytest

kconfiglib = pytest.importorskip("kconfiglib")

REPO_ROOT = Path(__file__).resolve().parents[2]
ESP_DIR = REPO_ROOT / "examples" / "escape_room" / "esp"
TARGETS = ("esp32", "esp32s3", "esp32c6")
TWAI_PINS = ("HQ_HAL_CAN_TWAI_TX_GPIO", "HQ_HAL_CAN_TWAI_RX_GPIO")


def channels(prefix, count):
    return tuple(
        f"{prefix}_{direction}{index}_GPIO"
        for direction in ("OUT", "IN")
        for index in range(1, count + 1)
    )


# Project: (GPIO symbols of its Kconfig.projbuild, defconfig if it uses CAN).
PROJECTS = {
    "node": (channels("ER_NODE", 4), "escape_room_node_esp.defconfig"),
    "mqtt_node": (channels("ER_NODE", 4), None),
    "gateway": (channels("ER_GATEWAY", 2), "escape_room_gateway_esp.defconfig"),
}

FORBIDDEN = {
    "esp32": {
        # Strapping pins sampled at reset (datasheet, "Strapping Pins").
        "strapping": {0, 2, 5, 12, 15},
        # Wired to the SPI flash inside the module.
        "flash": set(range(6, 12)),
        # PSRAM clock and chip select on WROVER modules.
        "psram": {16, 17},
        # Console UART0 (soc/uart_pins.h).
        "uart0": {1, 3},
        # Not bonded out on WROOM modules (soc_caps.h, valid GPIO mask).
        "absent": {20, 24, 28, 29, 30, 31},
    },
    "esp32s3": {
        # Strapping pins sampled at reset (datasheet, "Strapping Pins").
        "strapping": {0, 3, 45, 46},
        # SPI flash (26-32) and octal PSRAM (33-37).
        "flash_psram": set(range(26, 38)),
        # USB-JTAG D-/D+ (GPIO docs).
        "usb_jtag": {19, 20},
        # Console UART0 (soc/uart_pins.h).
        "uart0": {43, 44},
        # Do not exist (soc_caps.h, valid GPIO mask).
        "absent": {22, 23, 24, 25},
    },
    "esp32c6": {
        # Strapping pins sampled at reset (GPIO docs).
        "strapping": {4, 5, 8, 9, 15},
        # SPI flash (GPIO docs).
        "flash": set(range(24, 31)),
        # USB-JTAG D-/D+ (GPIO docs).
        "usb_jtag": {12, 13},
        # Console UART0 (soc/uart_pins.h).
        "uart0": {16, 17},
        # Missing on the WROOM-1 (14) or MINI-1 (10, 11) module.
        "not_on_every_module": {10, 11, 14},
    },
}
# Pins without an output driver (soc_caps.h, valid output GPIO mask).
INPUT_ONLY = {"esp32": set(range(34, 40))}
GPIO_COUNT = {"esp32": 40, "esp32s3": 49, "esp32c6": 31}


def assignments(path):
    pairs = (
        line.removeprefix("CONFIG_").split("=", 1)
        for line in path.read_text(encoding="utf-8").splitlines()
        if line.startswith("CONFIG_")
    )
    return dict(pairs)


def target_pins(project, target):
    path = ESP_DIR / project / f"sdkconfig.defaults.{target}"
    return {name: int(value) for name, value in assignments(path).items()}


@pytest.mark.parametrize("target", TARGETS)
@pytest.mark.parametrize("project", PROJECTS)
def test_target_defaults_use_free_distinct_pins(project, target):
    symbols, defconfig = PROJECTS[project]
    pins = target_pins(project, target)

    assert set(pins) == set(symbols) | set(TWAI_PINS if defconfig else ())
    assert len(set(pins.values())) == len(pins), pins
    forbidden = set().union(*FORBIDDEN[target].values())
    for name, pin in pins.items():
        assert 0 <= pin < GPIO_COUNT[target], name
        assert pin not in forbidden, f"{name}=GPIO{pin}"
        if "_OUT" in name or name.endswith("TX_GPIO"):
            assert pin not in INPUT_ONLY.get(target, set()), name


@pytest.mark.parametrize("project", PROJECTS)
def test_common_defaults_leave_pins_to_the_target_files(project):
    common = assignments(ESP_DIR / project / "sdkconfig.defaults")

    assert not [name for name in common if name.endswith("_GPIO")]


@pytest.mark.parametrize("target", TARGETS)
@pytest.mark.parametrize("project", PROJECTS)
def test_project_kconfig_accepts_target_pins(tmp_path, project, target):
    symbols = "".join(
        f"config IDF_TARGET_{name.upper()}\n"
        "    bool\n"
        f"    default {'y' if name == target else 'n'}\n"
        for name in TARGETS
    )
    wrapper = tmp_path / "Kconfig"
    wrapper.write_text(
        f'{symbols}source "{ESP_DIR / project / "main" / "Kconfig.projbuild"}"\n',
        encoding="utf-8",
    )
    tree = kconfiglib.Kconfig(str(wrapper), warn=False)

    for name, pin in target_pins(project, target).items():
        if name in TWAI_PINS:
            continue
        symbol = tree.syms[name]
        symbol.set_value(str(pin))
        assert symbol.str_value == str(pin), name


@pytest.mark.skipif(shutil.which("cmake") is None, reason="cmake not found")
@pytest.mark.parametrize("target", TARGETS)
@pytest.mark.parametrize(
    "project", [name for name, (_, config) in PROJECTS.items() if config]
)
def test_twai_pins_reach_the_platform_configuration(tmp_path, project, target):
    defconfig = REPO_ROOT / "defconfig" / PROJECTS[project][1]
    script = tmp_path / "apply.cmake"
    script.write_text(
        f'set(IDF_TARGET "{target}")\n'
        f'set(CMAKE_CURRENT_SOURCE_DIR "{ESP_DIR / project}")\n'
        f'set(CMAKE_CURRENT_BINARY_DIR "{tmp_path}")\n'
        f'include("{ESP_DIR / "target_pins.cmake"}")\n'
        f'set(HQ_DEFCONFIG "{defconfig}")\n'
        "er_apply_target_pins(HQ_DEFCONFIG)\n",
        encoding="utf-8",
    )
    subprocess.run(["cmake", "-P", str(script)], check=True)

    tree = kconfiglib.Kconfig(str(REPO_ROOT / "Kconfig"), warn=False)
    tree.load_config(str(tmp_path / defconfig.name))
    pins = target_pins(project, target)
    assert {name: int(tree.syms[name].str_value) for name in TWAI_PINS} == {
        name: pins[name] for name in TWAI_PINS
    }

    project_file = (ESP_DIR / project / "CMakeLists.txt").read_text(
        encoding="utf-8"
    )
    assert "er_apply_target_pins(HQ_DEFCONFIG)" in project_file


# Root profile: the escape-room project whose pins the root build takes.
ROOT_PROFILES = {
    config: project for project, (_, config) in PROJECTS.items() if config
}


def profile_targets(defconfig):
    line = next(
        line
        for line in defconfig.read_text(encoding="utf-8").splitlines()
        if line.startswith("# hq-idf-targets:")
    )
    return line.split(":", 1)[1].split()


@pytest.mark.parametrize("name", ROOT_PROFILES)
def test_root_profile_pins_are_free_on_every_target(name):
    defconfig = REPO_ROOT / "defconfig" / name
    values = assignments(defconfig)
    pins = [int(values[symbol]) for symbol in TWAI_PINS]

    assert len(set(pins)) == len(pins), pins
    for target in profile_targets(defconfig):
        forbidden = set().union(*FORBIDDEN[target].values())
        for pin in pins:
            assert 0 <= pin < GPIO_COUNT[target], target
            assert pin not in forbidden, f"{target}: GPIO{pin}"
            assert pin not in INPUT_ONLY.get(target, set()), target


@pytest.mark.skipif(shutil.which("cmake") is None, reason="cmake not found")
@pytest.mark.parametrize("target", TARGETS)
@pytest.mark.parametrize("name", ROOT_PROFILES)
def test_root_project_takes_the_target_pins(tmp_path, name, target):
    script = tmp_path / "apply.cmake"
    script.write_text(
        f'set(IDF_TARGET "{target}")\n'
        f'set(CMAKE_CURRENT_SOURCE_DIR "{REPO_ROOT}")\n'
        f'set(CMAKE_CURRENT_BINARY_DIR "{tmp_path}")\n'
        f'include("{ESP_DIR / "target_pins.cmake"}")\n'
        f'set(HQ_DEFCONFIG "{REPO_ROOT / "defconfig" / name}")\n'
        "er_apply_root_target_pins(HQ_DEFCONFIG)\n"
        'file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/selected" "${HQ_DEFCONFIG}")\n',
        encoding="utf-8",
    )
    subprocess.run(["cmake", "-P", str(script)], check=True)

    selected = Path((tmp_path / "selected").read_text(encoding="utf-8"))
    assert selected == tmp_path / name
    values = assignments(selected)
    pins = target_pins(ROOT_PROFILES[name], target)
    assert {symbol: int(values[symbol]) for symbol in TWAI_PINS} == {
        symbol: pins[symbol] for symbol in TWAI_PINS
    }

    root_file = (REPO_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    assert "er_apply_root_target_pins(HQ_DEFCONFIG)" in root_file


def partitions(path):
    rows = (
        [field.strip() for field in line.split(",")]
        for line in path.read_text(encoding="utf-8").splitlines()
        if line and not line.startswith("#")
    )
    return {row[0]: row for row in rows}


def test_root_project_has_ota_slots_on_4mb_flash():
    defaults = assignments(REPO_ROOT / "sdkconfig.defaults")
    table = partitions(REPO_ROOT / "partitions.csv")

    assert defaults["PARTITION_TABLE_CUSTOM"] == "y"
    assert defaults["ESPTOOLPY_FLASHSIZE_4MB"] == "y"
    assert {"otadata", "ota_0", "ota_1", "storage"} <= set(table)
    assert table["ota_0"][4] == table["ota_1"][4]
    assert int(table["storage"][3], 16) + int(table["storage"][4], 16) <= 0x400000
