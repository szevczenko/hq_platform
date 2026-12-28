"""Validation for the standalone escape-room ESP Wi-Fi/CAN gateway."""

import subprocess
import sys
from pathlib import Path

import pytest

kconfiglib = pytest.importorskip("kconfiglib")

REPO_ROOT = Path(__file__).resolve().parents[2]
GATEWAY_DIR = REPO_ROOT / "examples" / "escape_room" / "esp" / "gateway"
GATEWAY_KCONFIG = GATEWAY_DIR / "main" / "Kconfig.projbuild"
PROFILE = REPO_ROOT / "defconfig" / "escape_room_gateway_esp.defconfig"
TARGETS = ("esp32", "esp32s3")
GPIO_DEFAULTS = {
    "ER_GATEWAY_OUT1_GPIO": 13,
    "ER_GATEWAY_OUT2_GPIO": 14,
    "ER_GATEWAY_IN1_GPIO": 22,
    "ER_GATEWAY_IN2_GPIO": 23,
}


def load_gateway_config(tmp_path: Path, target: str):
    target_symbols = "\n".join(
        f"config IDF_TARGET_{name.upper()}\n"
        "    bool\n"
        f"    default {'y' if name == target else 'n'}\n"
        for name in TARGETS
    )
    wrapper = tmp_path / f"Kconfig.{target}"
    wrapper.write_text(
        f'{target_symbols}\nsource "{GATEWAY_KCONFIG}"\n', encoding="utf-8"
    )
    return kconfiglib.Kconfig(str(wrapper), warn=False)


def sdkconfig_defaults(target):
    configured = {}
    lines = [
        line
        for name in ("sdkconfig.defaults", f"sdkconfig.defaults.{target}")
        for line in (GATEWAY_DIR / name).read_text(encoding="utf-8").splitlines()
    ]
    for line in lines:
        if not line.startswith("CONFIG_ER_GATEWAY_"):
            continue
        name, value = line.removeprefix("CONFIG_").split("=", 1)
        configured[name] = value[1:-1] if value.startswith('"') else value
    return configured


def test_profile_targets_and_gateway_component_selection():
    assert PROFILE.read_text(encoding="utf-8").splitlines()[0] == (
        "# hq-idf-targets: esp32 esp32s3"
    )

    tree = kconfiglib.Kconfig(str(REPO_ROOT / "Kconfig"), warn=False)
    tree.load_config(str(PROFILE))
    names = (
        "HQ_PLATFORM_ESP",
        "HQ_PLATFORM_POSIX",
        "HQ_CMD",
        "HQ_HAL_CAN",
        "HQ_CAN",
        "HQ_CANOPEN",
        "HQ_CAN_GATEWAY",
        "HQ_CANOPEN_SDO_CLIENT",
        "HQ_WIFI",
        "HQ_MONGOOSE",
        "HQ_NET",
        "HQ_NET_WIFI",
        "HQ_NET_ETH",
        "HQ_MQTT",
        "HQ_INTEGRATION_NODERED",
        "HQ_NODERED",
        "HQ_ENTITY_MQTT",
        "HQ_ENTITY_CANOPEN",
        "HQ_WIFI_PROVISIONING",
        "HQ_THINGSBOARD",
        "HQ_HOMEASSISTANT",
    )
    assert {name: tree.syms[name].str_value for name in names} == {
        "HQ_PLATFORM_ESP": "y",
        "HQ_PLATFORM_POSIX": "n",
        "HQ_CMD": "y",
        "HQ_HAL_CAN": "y",
        "HQ_CAN": "y",
        "HQ_CANOPEN": "y",
        "HQ_CAN_GATEWAY": "y",
        "HQ_CANOPEN_SDO_CLIENT": "y",
        "HQ_WIFI": "y",
        "HQ_MONGOOSE": "y",
        "HQ_NET": "y",
        "HQ_NET_WIFI": "y",
        "HQ_NET_ETH": "n",
        "HQ_MQTT": "y",
        "HQ_INTEGRATION_NODERED": "y",
        "HQ_NODERED": "y",
        "HQ_ENTITY_MQTT": "y",
        "HQ_ENTITY_CANOPEN": "n",
        "HQ_WIFI_PROVISIONING": "n",
        "HQ_THINGSBOARD": "n",
        "HQ_HOMEASSISTANT": "n",
    }
    assert "HQ_ENTITY_MQTT_HEARTBEAT_TIMEOUT_MS" not in tree.syms


@pytest.mark.parametrize("target", TARGETS)
def test_sdkconfig_defaults_match_target_kconfig(tmp_path, target):
    tree = load_gateway_config(tmp_path, target)
    configured = sdkconfig_defaults(target)

    assert set(GPIO_DEFAULTS) <= set(configured)
    others = set(configured) - set(GPIO_DEFAULTS)
    assert {name: configured[name] for name in others} == {
        name: tree.syms[name].str_value for name in others
    }


def test_esp32_rejects_nonexistent_gpios(tmp_path):
    tree = load_gateway_config(tmp_path, "esp32")

    for name, default in GPIO_DEFAULTS.items():
        symbol = tree.syms[name]
        assert symbol.set_value("40")
        assert symbol.str_value == str(default), name


def test_gpio_help_documents_target_specific_conflicts(tmp_path):
    tree = load_gateway_config(tmp_path, "esp32")

    for name in GPIO_DEFAULTS:
        help_text = " ".join(tree.syms[name].nodes[0].help.split())
        assert "ESP32-WROOM-32" in help_text, name
        assert "ESP32-S3" in help_text and "GPIO26-37" in help_text, name


def test_project_builds_shared_device_mqtt_adapter_and_can_gateway():
    project = (GATEWAY_DIR / "CMakeLists.txt").read_text(encoding="utf-8")
    component = (GATEWAY_DIR / "main" / "CMakeLists.txt").read_text(
        encoding="utf-8"
    )

    assert "escape_room_gateway_esp.defconfig" in project
    assert "hq_can hq_canopen hq_can_gateway" in project
    assert "hq_integration hq_nodered hq_entity_mqtt hq_cmd" in project
    assert "${ER_DEVICE_DIR}/er_device.c" in component
    assert "hq_can hq_canopen hq_can_gateway" in component
    assert "hq_integration hq_nodered hq_entity_mqtt hq_cmd" in component
    assert "er_gateway.yaml" in component
    assert "er_multi_io.yaml" in component
    assert "er_rfid_node.yaml" in component
    assert "--gateway-table" in component
    assert "er_rfid_fake_posix" not in project + component


def test_main_combines_stored_wifi_identity_with_can_gateway():
    source = (GATEWAY_DIR / "main" / "main.c").read_text(encoding="utf-8")

    assert "er_device_storage_start(STORAGE_DEVICE, STORAGE_MOUNT)" in source
    assert "mqtt_config_init();" in source
    assert "hq_cmd_init()" in source
    assert "HQ_NET_WIFI_STARTUP_MODE_STATION_ONLY" in source
    assert "esp_efuse_mac_get_default(mac)" in source
    assert '"%s-%02x%02x%02x%02x%02x%02x"' in source
    assert "hq_entity_mqtt_start(dev)" in source
    assert "hq_can_init(&s_can, &can_config)" in source
    assert "er_device_init(&s_device, &device_config)" in source
    assert "er_gateway_init(&s_gateway, &gateway_config)" in source
    assert "gateway_config.devices = hq_can_gateway_table" in source
    assert "er_gateway_step(&s_gateway)" in source
    assert ".poll = rfid_poll" in source
    assert "er_rfid_fake_posix" not in source


def test_ethernet_only_variant_remains_a_valid_kconfig_skeleton(tmp_path):
    profile = PROFILE.read_text(encoding="utf-8")
    profile = profile.replace(
        "CONFIG_HQ_WIFI=y", "# CONFIG_HQ_WIFI is not set"
    )
    profile = profile.replace(
        "CONFIG_HQ_NET_WIFI=y\n# CONFIG_HQ_NET_ETH is not set",
        "# CONFIG_HQ_NET_WIFI is not set\nCONFIG_HQ_NET_ETH=y",
    )
    defconfig = tmp_path / "escape_room_gateway_eth_only.defconfig"
    defconfig.write_text(profile, encoding="utf-8")

    tree = kconfiglib.Kconfig(str(REPO_ROOT / "Kconfig"), warn=False)
    tree.load_config(str(defconfig))
    names = (
        "HQ_PLATFORM_ESP",
        "HQ_WIFI",
        "HQ_NET",
        "HQ_NET_WIFI",
        "HQ_NET_ETH",
        "HQ_MQTT",
        "HQ_INTEGRATION_NODERED",
        "HQ_CAN_GATEWAY",
    )
    assert {name: tree.syms[name].str_value for name in names} == {
        "HQ_PLATFORM_ESP": "y",
        "HQ_WIFI": "n",
        "HQ_NET": "y",
        "HQ_NET_WIFI": "n",
        "HQ_NET_ETH": "y",
        "HQ_MQTT": "y",
        "HQ_INTEGRATION_NODERED": "y",
        "HQ_CAN_GATEWAY": "y",
    }

    result = subprocess.run(
        [
            sys.executable,
            str(REPO_ROOT / "scripts" / "validate_config.py"),
            str(REPO_ROOT / "Kconfig"),
            str(defconfig),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert result.returncode == 0, result.stdout + result.stderr


def test_gateway_runs_in_its_own_task_without_test_components():
    project = (GATEWAY_DIR / "CMakeLists.txt").read_text(encoding="utf-8")
    source = (GATEWAY_DIR / "main" / "main.c").read_text(encoding="utf-8")

    assert "set(COMPONENTS main)" in project
    assert 'file(MAKE_DIRECTORY "${HQ_CODEGEN_OUT_DIR}")' in project
    assert "CONFIG_ER_GATEWAY_TASK_STACK_SIZE" in source
    assert "osal_task_create(&task, \"er_gateway\", gateway_task" in source
