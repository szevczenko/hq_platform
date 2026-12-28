"""Validation for the standalone escape-room ESP node pin configuration."""

from pathlib import Path

import pytest

kconfiglib = pytest.importorskip("kconfiglib")

REPO_ROOT = Path(__file__).resolve().parents[2]
NODE_DIR = REPO_ROOT / "examples" / "escape_room" / "esp" / "node"
NODE_KCONFIG = NODE_DIR / "main" / "Kconfig.projbuild"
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


@pytest.mark.parametrize("target", TARGETS)
def test_gpio_defaults_match_esp32_wroom_baseline(tmp_path, target):
    tree = load_node_config(tmp_path, target)

    assert {
        name: int(tree.syms[name].str_value) for name in GPIO_DEFAULTS
    } == GPIO_DEFAULTS


def test_esp32_target_defaults_match_kconfig():
    configured = {}
    lines = (NODE_DIR / "sdkconfig.defaults.esp32").read_text(
        encoding="utf-8"
    ).splitlines()
    for line in lines:
        if line.startswith("CONFIG_ER_NODE_"):
            name, value = line.removeprefix("CONFIG_").split("=", 1)
            if name in GPIO_DEFAULTS:
                configured[name] = int(value)

    assert configured == GPIO_DEFAULTS


def test_esp32c6_rejects_nonexistent_gpios(tmp_path):
    tree = load_node_config(tmp_path, "esp32c6")

    for name, default in GPIO_DEFAULTS.items():
        symbol = tree.syms[name]
        assert symbol.set_value("31")
        assert symbol.str_value == str(default), name


def test_gpio_help_documents_target_specific_conflicts(tmp_path):
    tree = load_node_config(tmp_path, "esp32")

    for name in GPIO_DEFAULTS:
        help_text = " ".join(tree.syms[name].nodes[0].help.split())
        assert "ESP32-WROOM-32" in help_text, name
        assert "ESP32-S3" in help_text and "GPIO26-37" in help_text, name
        assert "ESP32-C6" in help_text and "GPIO24-30" in help_text, name
