"""Validation for the standalone escape-room ESP MQTT node."""

from pathlib import Path

import pytest

kconfiglib = pytest.importorskip("kconfiglib")

REPO_ROOT = Path(__file__).resolve().parents[2]
NODE_DIR = REPO_ROOT / "examples" / "escape_room" / "esp" / "mqtt_node"
NODE_KCONFIG = NODE_DIR / "main" / "Kconfig.projbuild"
PROFILE = REPO_ROOT / "defconfig" / "escape_room_node_mqtt_esp.defconfig"
TARGETS = ("esp32", "esp32s3", "esp32c6")
GPIO_DEFAULTS = {
    "ER_NODE_OUT1_GPIO": 13,
    "ER_NODE_OUT2_GPIO": 14,
    "ER_NODE_OUT3_GPIO": 18,
    "ER_NODE_OUT4_GPIO": 21,
    "ER_NODE_IN1_GPIO": 22,
    "ER_NODE_IN2_GPIO": 23,
    "ER_NODE_IN3_GPIO": 25,
    "ER_NODE_IN4_GPIO": 27,
}


def load_node_config(tmp_path: Path, target: str):
    target_symbols = "\n".join(
        f"config IDF_TARGET_{name.upper()}\n"
        "    bool\n"
        f"    default {'y' if name == target else 'n'}\n"
        for name in TARGETS
    )
    wrapper = tmp_path / f"Kconfig.{target}"
    wrapper.write_text(
        f'{target_symbols}\nsource "{NODE_KCONFIG}"\n', encoding="utf-8"
    )
    return kconfiglib.Kconfig(str(wrapper), warn=False)


def sdkconfig_defaults(target):
    configured = {}
    lines = [
        line
        for name in ("sdkconfig.defaults", f"sdkconfig.defaults.{target}")
        for line in (NODE_DIR / name).read_text(encoding="utf-8").splitlines()
    ]
    for line in lines:
        if not line.startswith("CONFIG_ER_NODE_"):
            continue
        name, value = line.removeprefix("CONFIG_").split("=", 1)
        configured[name] = value[1:-1] if value.startswith('"') else value
    return configured


def test_profile_targets_and_mqtt_component_selection():
    assert PROFILE.read_text(encoding="utf-8").splitlines()[0] == (
        "# hq-idf-targets: esp32 esp32s3 esp32c6"
    )

    tree = kconfiglib.Kconfig(str(REPO_ROOT / "Kconfig"), warn=False)
    tree.load_config(str(PROFILE))
    names = (
        "HQ_PLATFORM_ESP",
        "HQ_PLATFORM_POSIX",
        "HQ_CMD",
        "HQ_WIFI",
        "HQ_MONGOOSE",
        "HQ_NET",
        "HQ_NET_WIFI",
        "HQ_MQTT",
        "HQ_INTEGRATION_NODERED",
        "HQ_NODERED",
        "HQ_ENTITY_MQTT",
        "HQ_ENTITY_CANOPEN",
        "HQ_CAN",
        "HQ_WIFI_PROVISIONING",
        "HQ_THINGSBOARD",
        "HQ_HOMEASSISTANT",
    )
    assert {name: tree.syms[name].str_value for name in names} == {
        "HQ_PLATFORM_ESP": "y",
        "HQ_PLATFORM_POSIX": "n",
        "HQ_CMD": "y",
        "HQ_WIFI": "y",
        "HQ_MONGOOSE": "y",
        "HQ_NET": "y",
        "HQ_NET_WIFI": "y",
        "HQ_MQTT": "y",
        "HQ_INTEGRATION_NODERED": "y",
        "HQ_NODERED": "y",
        "HQ_ENTITY_MQTT": "y",
        "HQ_ENTITY_CANOPEN": "n",
        "HQ_CAN": "n",
        "HQ_WIFI_PROVISIONING": "n",
        "HQ_THINGSBOARD": "n",
        "HQ_HOMEASSISTANT": "n",
    }
    assert "HQ_ENTITY_MQTT_HEARTBEAT_TIMEOUT_MS" not in tree.syms


@pytest.mark.parametrize("target", TARGETS)
def test_sdkconfig_defaults_match_target_kconfig(tmp_path, target):
    tree = load_node_config(tmp_path, target)
    configured = sdkconfig_defaults(target)

    assert set(GPIO_DEFAULTS) <= set(configured)
    others = set(configured) - set(GPIO_DEFAULTS)
    assert {name: configured[name] for name in others} == {
        name: tree.syms[name].str_value for name in others
    }


def test_esp32c6_rejects_nonexistent_gpios(tmp_path):
    tree = load_node_config(tmp_path, "esp32c6")

    for name, default in GPIO_DEFAULTS.items():
        symbol = tree.syms[name]
        assert symbol.set_value("31")
        assert symbol.str_value == str(default), name


def test_project_builds_shared_device_with_mqtt_adapter_only():
    project = (NODE_DIR / "CMakeLists.txt").read_text(encoding="utf-8")
    component = (NODE_DIR / "main" / "CMakeLists.txt").read_text(encoding="utf-8")

    assert "escape_room_node_mqtt_esp.defconfig" in project
    assert "hq_nodered hq_entity_mqtt hq_cmd" in project
    assert "${ER_DEVICE_DIR}/er_device.c" in component
    assert "hq_integration hq_nodered hq_entity_mqtt hq_cmd" in component
    assert "hq_entity_canopen" not in project + component
    assert "er_multi_io.yaml" in component


def test_main_uses_stored_configuration_and_base_mac_identity():
    source = (NODE_DIR / "main" / "main.c").read_text(encoding="utf-8")

    assert "er_device_storage_start(STORAGE_DEVICE, STORAGE_MOUNT)" in source
    assert "mqtt_config_init();" in source
    assert "hq_cmd_init()" in source
    assert "HQ_NET_WIFI_STARTUP_MODE_STATION_ONLY" in source
    assert "mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS)" in source
    assert "esp_efuse_mac_get_default(mac)" in source
    assert '"%s-%02x%02x%02x%02x%02x%02x"' in source
    assert "hq_entity_mqtt_start(dev)" in source
    assert "er_device_init(&s_device, &device_config)" in source
