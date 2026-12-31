"""Unit tests for the profile-level Kconfig symbols.

The Kconfig tree is the contract every profile relies on: a symbol that is
missing, hidden (no prompt), undocumented (no help) or wired to the wrong
dependency silently changes which components a defconfig builds. These tests
pin the integration choice, the network service with its backends and the
lifecycle gates, and they re-run the negative configuration tests through
``scripts/validate_config.py`` so an inconsistent defconfig is proven to fail
at configure time.

The tests only need ``kconfiglib`` (a hard requirement of the build) and are
skipped when it is not importable in the interpreter running pytest.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path
from typing import Iterable, Set

import pytest

kconfiglib = pytest.importorskip("kconfiglib")

REPO_ROOT = Path(__file__).resolve().parents[2]
KCONFIG = REPO_ROOT / "Kconfig"
NEGATIVE_DIR = REPO_ROOT / "tests" / "config_negative"
SCRIPTS_DIR = REPO_ROOT / "scripts"

LIFECYCLE_GATES = (
    "HQ_APP_GATE_NETWORK",
    "HQ_APP_GATE_PROVISIONING",
    "HQ_APP_GATE_TLS",
    "HQ_APP_GATE_SYNC",
    "HQ_APP_GATE_HEARTBEAT",
)

# Gate -> the component whose signal the gate waits for.
GATE_DEPENDENCIES = {
    "HQ_APP_GATE_NETWORK": "HQ_NET",
    "HQ_APP_GATE_PROVISIONING": "HQ_WIFI_PROVISIONING",
    "HQ_APP_GATE_TLS": "HQ_MQTT",
    "HQ_APP_GATE_SYNC": "HQ_THINGSBOARD",
}

INTEGRATION_OPTIONS = (
    "HQ_INTEGRATION_NONE",
    "HQ_INTEGRATION_THINGSBOARD",
    "HQ_INTEGRATION_HOMEASSISTANT",
    "HQ_INTEGRATION_NODERED",
)


@pytest.fixture(scope="module")
def config() -> "kconfiglib.Kconfig":
    """The Kconfig tree evaluated with the built-in defaults."""

    return kconfiglib.Kconfig(str(KCONFIG))


def expression_names(expression) -> Set[str]:
    """Names of the symbols/choices referenced by a Kconfig expression."""

    if isinstance(expression, tuple):
        names: Set[str] = set()
        for operand in expression[1:]:
            names |= expression_names(operand)
        return names
    if not isinstance(expression, str) and hasattr(expression, "name"):
        return {expression.name}
    return set()


def is_prompted(symbol) -> bool:
    """True when the symbol (or one of its menu entries) is shown."""

    return any(node.prompt for node in symbol.nodes)


def is_documented(symbol) -> bool:
    """True when the symbol carries help text in the menu."""

    return any(node.help for node in symbol.nodes)


def loaded(tmp_path: Path, body: str):
    """Load an ad-hoc defconfig into a fresh Kconfig tree."""

    defconfig = tmp_path / "ad_hoc.defconfig"
    defconfig.write_text(body, encoding="utf-8")
    tree = kconfiglib.Kconfig(str(KCONFIG))
    tree.load_config(str(defconfig))
    return tree


def values(tree: "kconfiglib.Kconfig", names: Iterable[str]) -> dict:
    """Resolved string values of the named symbols."""

    return {name: tree.syms[name].str_value for name in names}


def test_entity_component_is_documented_and_opt_in(config):
    """The entity runtime remains opt-in in the default configuration."""

    symbol = config.syms["HQ_ENTITY"]
    assert is_prompted(symbol), "HQ_ENTITY"
    assert is_documented(symbol), "HQ_ENTITY"
    assert symbol.str_value == "n"


def test_entity_blocks_component_is_documented_and_requires_entity_and_io(config):
    """Entity blocks are opt-in and require the runtime and both I/O services."""

    symbol = config.syms["HQ_ENTITY_BLOCKS"]
    assert is_prompted(symbol), "HQ_ENTITY_BLOCKS"
    assert is_documented(symbol), "HQ_ENTITY_BLOCKS"
    assert symbol.str_value == "n"
    assert {"HQ_ENTITY", "HQ_INPUT", "HQ_OUTPUT"} <= expression_names(
        symbol.direct_dep
    )


def test_entity_mqtt_component_is_documented_and_requires_entity_and_integration(config):
    """The MQTT entity adapter is opt-in and requires its runtime and transport API."""

    symbol = config.syms["HQ_ENTITY_MQTT"]
    assert is_prompted(symbol), "HQ_ENTITY_MQTT"
    assert is_documented(symbol), "HQ_ENTITY_MQTT"
    assert symbol.str_value == "n"
    assert {"HQ_ENTITY", "HQ_INTEGRATION_API"} <= expression_names(
        symbol.direct_dep
    )


def test_entity_canopen_component_is_documented_and_requires_entity_and_canopen(config):
    """The CANopen entity adapter is opt-in and requires its runtime and stack."""

    symbol = config.syms["HQ_ENTITY_CANOPEN"]
    assert is_prompted(symbol), "HQ_ENTITY_CANOPEN"
    assert is_documented(symbol), "HQ_ENTITY_CANOPEN"
    assert symbol.str_value == "n"
    assert {"HQ_ENTITY", "HQ_CANOPEN"} <= expression_names(symbol.direct_dep)


def test_can_gateway_component_is_documented_and_requires_can_stack(config):
    """The CAN gateway requires its fieldbus, entity and integration dependencies."""

    symbol = config.syms["HQ_CAN_GATEWAY"]
    assert is_prompted(symbol), "HQ_CAN_GATEWAY"
    assert is_documented(symbol), "HQ_CAN_GATEWAY"
    assert symbol.str_value == "n"
    dependencies = expression_names(symbol.direct_dep)
    assert {"HQ_CAN", "HQ_CANOPEN", "HQ_ENTITY", "HQ_INTEGRATION_API"} <= dependencies
    assert "HQ_PUZZLE" not in dependencies


def test_can_gateway_selects_documented_sdo_client(config):
    """The gateway derives the stack's SDO client feature from its Kconfig."""

    gateway = config.syms["HQ_CAN_GATEWAY"]
    client = config.syms["HQ_CANOPEN_SDO_CLIENT"]
    assert is_documented(client)
    assert client.str_value == "n"
    assert "HQ_CANOPEN" in expression_names(client.direct_dep)
    assert "HQ_CANOPEN_SDO_CLIENT" in {
        selected.name for selected, _ in gateway.selects
    }

    profile = kconfiglib.Kconfig(str(KCONFIG))
    profile.load_config(str(REPO_ROOT / "defconfig" / "escape_room_gateway.defconfig"))
    assert profile.syms["HQ_CAN_GATEWAY"].str_value == "y"
    assert profile.syms["HQ_CANOPEN_SDO_CLIENT"].str_value == "y"


def test_can_gateway_command_queue_is_visible_bounded_and_configurable(config, tmp_path):
    """Each CAN node has a bounded command queue with a default depth of four."""

    symbol = config.syms["HQ_CAN_GATEWAY_CMD_QUEUE"]
    assert is_prompted(symbol), "HQ_CAN_GATEWAY_CMD_QUEUE"
    assert is_documented(symbol), "HQ_CAN_GATEWAY_CMD_QUEUE"
    assert "HQ_CAN_GATEWAY" in expression_names(symbol.direct_dep)
    low, high, _ = symbol.ranges[0]
    assert (low.str_value, high.str_value) == ("1", "16")

    profile = (REPO_ROOT / "defconfig" / "escape_room_gateway.defconfig").read_text(
        encoding="utf-8"
    )
    tree = loaded(tmp_path, profile)
    assert tree.syms["HQ_CAN_GATEWAY_CMD_QUEUE"].str_value == "4"
    tree = loaded(tmp_path, profile + "\nCONFIG_HQ_CAN_GATEWAY_CMD_QUEUE=7\n")
    assert tree.syms["HQ_CAN_GATEWAY_CMD_QUEUE"].str_value == "7"


@pytest.mark.parametrize(
    ("name", "default", "bounds", "other"),
    (
        ("HQ_CAN_GATEWAY_MAX_NODES", "8", ("1", "8"), "3"),
        ("HQ_CAN_GATEWAY_CHILD_STATE_MAX", "1024", ("128", "4096"), "2048"),
    ),
)
def test_can_gateway_memory_bounds_are_visible_and_configurable(
    config, tmp_path, name, default, bounds, other
):
    """The node table and the child state document have bounded sizes."""

    symbol = config.syms[name]
    assert is_prompted(symbol), name
    assert is_documented(symbol), name
    assert "HQ_CAN_GATEWAY" in expression_names(symbol.direct_dep)
    low, high, _ = symbol.ranges[0]
    assert (low.str_value, high.str_value) == bounds

    profile = (REPO_ROOT / "defconfig" / "escape_room_gateway.defconfig").read_text(
        encoding="utf-8"
    )
    tree = loaded(tmp_path, profile)
    assert tree.syms[name].str_value == default
    tree = loaded(tmp_path, f"{profile}\nCONFIG_{name}={other}\n")
    assert tree.syms[name].str_value == other


def test_mqtt_certificate_size_is_visible_bounded_and_configurable(config, tmp_path):
    """The static certificate buffers can be sized per product."""

    symbol = config.syms["MQTT_CERT_MAX_SIZE"]
    assert is_prompted(symbol), "MQTT_CERT_MAX_SIZE"
    assert is_documented(symbol), "MQTT_CERT_MAX_SIZE"
    assert "HQ_MQTT" in expression_names(symbol.direct_dep)
    low, high, _ = symbol.ranges[0]
    assert (low.str_value, high.str_value) == ("2048", "16384")

    profile = (REPO_ROOT / "defconfig" / "escape_room_gateway_esp.defconfig").read_text(
        encoding="utf-8"
    )
    tree = loaded(tmp_path, profile)
    assert tree.syms["MQTT_CERT_MAX_SIZE"].str_value == "2560"


def test_entity_mqtt_has_no_heartbeat_timeout_of_its_own(config):
    """Heartbeat supervision belongs to the application, not to the adapter."""

    assert "HQ_ENTITY_MQTT_HEARTBEAT_TIMEOUT_MS" not in config.syms


def test_output_component_is_documented_and_requires_hal(config, tmp_path):
    """The output service follows the HAL like the existing input service."""

    symbol = config.syms["HQ_OUTPUT"]
    assert is_prompted(symbol), "HQ_OUTPUT"
    assert is_documented(symbol), "HQ_OUTPUT"
    assert symbol.str_value == "y"
    assert "HQ_HAL" in expression_names(symbol.direct_dep)

    tree = loaded(tmp_path, "# CONFIG_HQ_HAL is not set\n")
    assert tree.syms["HQ_OUTPUT"].str_value == "n"


def test_integration_choice_is_exclusive(config):
    """HQ_INTEGRATION is a choice with the four documented options."""

    choice = next(choice for choice in config.choices if choice.name == "HQ_INTEGRATION")

    assert [symbol.name for symbol in choice.syms] == list(INTEGRATION_OPTIONS)
    assert any(node.prompt for node in choice.nodes)
    for symbol in choice.syms:
        assert is_prompted(symbol), symbol.name
        assert is_documented(symbol), symbol.name

    # Every real integration needs the messaging transport; the "none" option
    # must stay selectable without it so a device can build without MQTT.
    for symbol in choice.syms:
        if symbol.name == "HQ_INTEGRATION_NONE":
            assert "HQ_MQTT" not in expression_names(symbol.direct_dep)
        else:
            assert "HQ_MQTT" in expression_names(symbol.direct_dep), symbol.name


def test_nodered_symbol_follows_the_integration_choice(config):
    """The Node-RED bridge is a derived symbol of its own choice option."""

    symbol = config.syms["HQ_NODERED"]
    assert is_documented(symbol), "HQ_NODERED"
    # Not prompted: the profile selects the integration, the component
    # symbol follows it, exactly as for the other two implementations.
    assert not is_prompted(symbol), "HQ_NODERED"
    assert symbol.str_value == "n"
    assert {"HQ_MQTT", "HQ_OSAL"} <= expression_names(symbol.direct_dep)


def test_nodered_symbol_is_enabled_by_its_option(tmp_path):
    """Selecting the Node-RED integration enables the component and nothing else."""

    tree = loaded(
        tmp_path,
        "CONFIG_HQ_PLATFORM_POSIX=y\nCONFIG_HQ_INTEGRATION_NODERED=y\n",
    )

    assert values(
        tree,
        (
            "HQ_INTEGRATION_NODERED",
            "HQ_NODERED",
            "HQ_THINGSBOARD",
            "HQ_HOMEASSISTANT",
        ),
    ) == {
        "HQ_INTEGRATION_NODERED": "y",
        "HQ_NODERED": "y",
        "HQ_THINGSBOARD": "n",
        "HQ_HOMEASSISTANT": "n",
    }


def test_nodered_command_window_is_visible_and_bounded(tmp_path):
    """The command idempotency window is a documented, served symbol of the bridge."""

    tree = loaded(tmp_path, "CONFIG_HQ_INTEGRATION_NODERED=y\n")
    symbol = tree.syms["HQ_NODERED_COMMAND_WINDOW"]
    assert is_prompted(symbol), "HQ_NODERED_COMMAND_WINDOW"
    assert is_documented(symbol), "HQ_NODERED_COMMAND_WINDOW"
    assert symbol.str_value == "16"
    assert "HQ_NODERED" in expression_names(symbol.direct_dep)

    ranges = symbol.ranges
    assert len(ranges) == 1
    low, high, condition = ranges[0]
    assert (low.str_value, high.str_value) == ("1", "64")
    assert "HQ_NODERED" in expression_names(condition)


@pytest.mark.parametrize("value", ("1", "32", "64"))
def test_nodered_command_window_accepts_configured_values(tmp_path, value):
    """A defconfig can raise or lower the window within its documented range."""

    tree = loaded(
        tmp_path,
        f"CONFIG_HQ_INTEGRATION_NODERED=y\nCONFIG_HQ_NODERED_COMMAND_WINDOW={value}\n",
    )
    assert tree.syms["HQ_NODERED_COMMAND_WINDOW"].str_value == value


def test_nodered_command_window_needs_the_bridge(tmp_path):
    """Without the Node-RED bridge the window is not a symbol of the image."""

    tree = loaded(tmp_path, "# CONFIG_HQ_NODERED is not set\n")
    assert tree.syms["HQ_NODERED_COMMAND_WINDOW"].str_value == ""


def test_nodered_worker_stack_is_visible_and_bounded(tmp_path):
    """The stack of the retry task of the bridge is a bounded setting."""

    tree = loaded(tmp_path, "CONFIG_HQ_INTEGRATION_NODERED=y\n")
    symbol = tree.syms["HQ_NODERED_WORKER_STACK_SIZE"]
    assert is_prompted(symbol), "HQ_NODERED_WORKER_STACK_SIZE"
    assert is_documented(symbol), "HQ_NODERED_WORKER_STACK_SIZE"
    assert symbol.str_value == "4096"
    assert "HQ_NODERED" in expression_names(symbol.direct_dep)

    low, high, _ = symbol.ranges[0]
    assert (low.str_value, high.str_value) == ("3072", "16384")


def test_nodered_deferred_timeout_is_visible_and_bounded(tmp_path):
    """The time a deferred command may take is a documented symbol of the bridge."""

    tree = loaded(tmp_path, "CONFIG_HQ_INTEGRATION_NODERED=y\n")
    symbol = tree.syms["HQ_NODERED_DEFERRED_TIMEOUT_MS"]
    assert is_prompted(symbol), "HQ_NODERED_DEFERRED_TIMEOUT_MS"
    assert is_documented(symbol), "HQ_NODERED_DEFERRED_TIMEOUT_MS"
    assert symbol.str_value == "10000"
    assert "HQ_NODERED" in expression_names(symbol.direct_dep)

    ranges = symbol.ranges
    assert len(ranges) == 1
    low, high, condition = ranges[0]
    assert (low.str_value, high.str_value) == ("100", "600000")
    assert "HQ_NODERED" in expression_names(condition)


def test_nodered_deferred_timeout_needs_the_bridge(tmp_path):
    """Without the Node-RED bridge there is no deferred command to time out."""

    tree = loaded(tmp_path, "# CONFIG_HQ_NODERED is not set\n")
    assert tree.syms["HQ_NODERED_DEFERRED_TIMEOUT_MS"].str_value == ""


def test_nodered_health_period_is_visible_and_bounded(tmp_path):
    """The health period is a documented, served symbol of the bridge; 0 turns it off."""

    tree = loaded(tmp_path, "CONFIG_HQ_INTEGRATION_NODERED=y\n")
    symbol = tree.syms["HQ_NODERED_HEALTH_PERIOD_S"]
    assert is_prompted(symbol), "HQ_NODERED_HEALTH_PERIOD_S"
    assert is_documented(symbol), "HQ_NODERED_HEALTH_PERIOD_S"
    assert symbol.str_value == "30"
    assert "HQ_NODERED" in expression_names(symbol.direct_dep)

    ranges = symbol.ranges
    assert len(ranges) == 1
    low, high, condition = ranges[0]
    # 0 is offered so a profile can silence the document of an idle device.
    assert (low.str_value, high.str_value) == ("0", "3600")
    assert "HQ_NODERED" in expression_names(condition)


@pytest.mark.parametrize("value", ("0", "30", "3600"))
def test_nodered_health_period_accepts_configured_values(tmp_path, value):
    """A defconfig can shorten, lengthen or switch off the health document."""

    tree = loaded(
        tmp_path,
        "CONFIG_HQ_INTEGRATION_NODERED=y\n"
        f"CONFIG_HQ_NODERED_HEALTH_PERIOD_S={value}\n",
    )
    assert tree.syms["HQ_NODERED_HEALTH_PERIOD_S"].str_value == value


def test_nodered_health_period_needs_the_bridge(tmp_path):
    """Without the Node-RED bridge there is no health document to schedule."""

    tree = loaded(tmp_path, "# CONFIG_HQ_NODERED is not set\n")
    assert tree.syms["HQ_NODERED_HEALTH_PERIOD_S"].str_value == ""


def test_nodered_profile_selects_the_bridge():
    """defconfig/posix_nodered.defconfig builds the Node-RED integration only."""

    tree = kconfiglib.Kconfig(str(KCONFIG))
    tree.load_config(str(REPO_ROOT / "defconfig" / "posix_nodered.defconfig"))

    assert values(
        tree,
        (
            "HQ_INTEGRATION_NODERED",
            "HQ_NODERED",
            "HQ_THINGSBOARD",
            "HQ_HOMEASSISTANT",
            "HQ_MQTT",
            "HQ_APP_GATE_SYNC",
        ),
    ) == {
        "HQ_INTEGRATION_NODERED": "y",
        "HQ_NODERED": "y",
        "HQ_THINGSBOARD": "n",
        "HQ_HOMEASSISTANT": "n",
        "HQ_MQTT": "y",
        "HQ_APP_GATE_SYNC": "n",
    }


def test_network_service_and_backends_are_visible(config):
    """HQ_NET and its backends are documented, prompted symbols."""

    for name in ("HQ_NET", "HQ_NET_WIFI", "HQ_NET_ETH"):
        symbol = config.syms[name]
        assert is_prompted(symbol), name
        assert is_documented(symbol), name

    # HQ_NET is not selectable without a backend, so "no backend" means "no
    # network". The Wi-Fi backend needs the Wi-Fi component; the Ethernet
    # backend is an ESP-IDF platform backend.
    assert {"HQ_NET_WIFI", "HQ_NET_ETH"} <= expression_names(config.syms["HQ_NET"].direct_dep)
    assert "HQ_OSAL" in expression_names(config.syms["HQ_NET"].direct_dep)
    assert "HQ_WIFI" in expression_names(config.syms["HQ_NET_WIFI"].direct_dep)
    assert "HQ_WIFI" not in expression_names(config.syms["HQ_NET_ETH"].direct_dep)
    assert "HQ_PLATFORM_ESP" in expression_names(config.syms["HQ_NET_ETH"].direct_dep)


def test_network_service_is_not_bound_to_wifi(config):
    """The service asks for a backend, not for the Wi-Fi component directly."""

    assert "HQ_WIFI" not in expression_names(config.syms["HQ_NET"].direct_dep)


def test_can_symbols_are_visible_and_layered(config):
    """The CAN HAL and the CAN service are opt-in, and the service needs the HAL."""

    for name in ("HQ_HAL_CAN", "HQ_CAN"):
        symbol = config.syms[name]
        assert is_prompted(symbol), name
        assert is_documented(symbol), name
        assert symbol.str_value == "n", name

    assert "HQ_HAL" in expression_names(config.syms["HQ_HAL_CAN"].direct_dep)
    assert {"HQ_HAL_CAN", "HQ_OSAL"} <= expression_names(config.syms["HQ_CAN"].direct_dep)


def test_j1939_symbols_are_visible_and_need_the_can_service(config):
    """The J1939 stack is opt-in and runs on the CAN service, not on the HAL."""

    for name in ("HQ_J1939", "HQ_J1939_MAX_MESSAGE", "HQ_J1939_RX_SESSIONS"):
        symbol = config.syms[name]
        assert is_documented(symbol), name
    assert is_prompted(config.syms["HQ_J1939"])
    assert config.syms["HQ_J1939"].str_value == "n"
    assert {"HQ_CAN", "HQ_OSAL"} <= expression_names(config.syms["HQ_J1939"].direct_dep)


def test_canopen_symbol_is_visible_and_needs_the_can_service(config):
    symbol = config.syms["HQ_CANOPEN"]
    assert is_documented(symbol) and is_prompted(symbol)
    assert symbol.str_value == "n"
    assert {"HQ_CAN", "HQ_OSAL"} <= expression_names(symbol.direct_dep)


def test_mqtt_max_subscriptions_is_visible_and_bounded(config):
    """The MQTT subscription table bound is a documented, server-side symbol."""

    symbol = config.syms["HQ_MQTT_MAX_SUBSCRIPTIONS"]
    assert is_prompted(symbol), "HQ_MQTT_MAX_SUBSCRIPTIONS"
    assert is_documented(symbol), "HQ_MQTT_MAX_SUBSCRIPTIONS"
    assert symbol.str_value == "10"
    assert "HQ_MQTT" in expression_names(symbol.direct_dep)

    ranges = symbol.ranges
    assert len(ranges) == 1
    low, high, condition = ranges[0]
    assert (low.str_value, high.str_value) == ("4", "64")
    assert "HQ_MQTT" in expression_names(condition)


@pytest.mark.parametrize("value", ("4", "24", "64"))
def test_mqtt_max_subscriptions_accepts_configured_values(tmp_path, value):
    """A defconfig can raise or lower the bound within its documented range."""

    tree = loaded(tmp_path, f"CONFIG_HQ_MQTT_MAX_SUBSCRIPTIONS={value}\n")
    assert tree.syms["HQ_MQTT_MAX_SUBSCRIPTIONS"].str_value == value


def test_lifecycle_gates_are_visible_symbols(config):
    """Every lifecycle gate is a prompted, documented symbol of the root tree."""

    for name in LIFECYCLE_GATES:
        symbol = config.syms[name]
        assert is_prompted(symbol), name
        assert is_documented(symbol), name
        assert symbol.str_value in ("y", "n"), name

    # The gates belong to the application layer they configure.
    for name in LIFECYCLE_GATES:
        assert "HQ_APP_SERVICES" in expression_names(config.syms[name].direct_dep), name


@pytest.mark.parametrize("gate, dependency", sorted(GATE_DEPENDENCIES.items()))
def test_gate_dependency(config, gate, dependency):
    """A gate cannot be enabled without the component whose signal it waits for."""

    assert dependency in expression_names(config.syms[gate].direct_dep)


def test_heartbeat_gate_needs_no_connectivity(config):
    """A device with no network still reports liveness."""

    assert not {
        "HQ_NET",
        "HQ_MQTT",
        "HQ_WIFI_PROVISIONING",
        "HQ_THINGSBOARD",
    } & expression_names(config.syms["HQ_APP_GATE_HEARTBEAT"].direct_dep)


def test_gates_default_to_the_historical_behaviour(config):
    """Gates follow their dependency instead of inventing a new default."""

    assert values(
        config,
        ("HQ_APP_GATE_NETWORK", "HQ_APP_GATE_TLS", "HQ_APP_GATE_SYNC", "HQ_APP_GATE_HEARTBEAT"),
    ) == {name: "y" for name in (
        "HQ_APP_GATE_NETWORK",
        "HQ_APP_GATE_TLS",
        "HQ_APP_GATE_SYNC",
        "HQ_APP_GATE_HEARTBEAT",
    )}
    # Provisioning is disabled by default, so its gate follows.
    assert config.syms["HQ_APP_GATE_PROVISIONING"].str_value == "n"


def test_no_network_profile_disables_every_consumer(tmp_path):
    """Dropping the Wi-Fi component removes the network and all its consumers."""

    tree = loaded(tmp_path, "# CONFIG_HQ_WIFI is not set\n")
    resolved = values(
        tree,
        (
            "HQ_WIFI",
            "HQ_NET",
            "HQ_NET_WIFI",
            "HQ_MQTT",
            "HQ_WIFI_PROVISIONING",
            "HQ_THINGSBOARD",
            "HQ_APP_GATE_NETWORK",
            "HQ_APP_GATE_TLS",
            "HQ_APP_GATE_SYNC",
            "HQ_APP_GATE_HEARTBEAT",
        ),
    )

    assert resolved == {
        "HQ_WIFI": "n",
        "HQ_NET": "n",
        "HQ_NET_WIFI": "n",
        "HQ_MQTT": "n",
        "HQ_WIFI_PROVISIONING": "n",
        "HQ_THINGSBOARD": "n",
        "HQ_APP_GATE_NETWORK": "n",
        "HQ_APP_GATE_TLS": "n",
        "HQ_APP_GATE_SYNC": "n",
        "HQ_APP_GATE_HEARTBEAT": "y",
    }


def test_no_network_profile_disables_the_connectivity_stack():
    """The shipped no-network profile builds none of the network components."""

    tree = kconfiglib.Kconfig(str(KCONFIG))
    tree.load_config(str(REPO_ROOT / "defconfig" / "posix_no_net.defconfig"))
    resolved = values(
        tree,
        (
            "HQ_NET",
            "HQ_NET_WIFI",
            "HQ_NET_ETH",
            "HQ_WIFI",
            "HQ_MONGOOSE",
            "HQ_MQTT",
            "HQ_THINGSBOARD",
            "HQ_WIFI_PROVISIONING",
            "HQ_OTA_HTTP",
        ),
    )

    assert resolved == {
        "HQ_NET": "n",
        "HQ_NET_WIFI": "n",
        "HQ_NET_ETH": "n",
        "HQ_WIFI": "n",
        "HQ_MONGOOSE": "n",
        "HQ_MQTT": "n",
        "HQ_THINGSBOARD": "n",
        "HQ_WIFI_PROVISIONING": "n",
        "HQ_OTA_HTTP": "n",
    }


@pytest.mark.parametrize("profile", ["posix", "posix_minimal", "esp", "esp_provisioning"])
def test_profiles_keep_the_historical_gates(profile):
    """The shipped profiles resolve to the gates their components provide."""

    tree = kconfiglib.Kconfig(str(KCONFIG))
    tree.load_config(str(REPO_ROOT / "defconfig" / f"{profile}.defconfig"))
    resolved = values(
        tree,
        (
            "HQ_APP_GATE_NETWORK",
            "HQ_APP_GATE_PROVISIONING",
            "HQ_APP_GATE_TLS",
            "HQ_APP_GATE_SYNC",
            "HQ_APP_GATE_HEARTBEAT",
        ),
    )

    assert resolved["HQ_APP_GATE_NETWORK"] == "y"
    assert resolved["HQ_APP_GATE_TLS"] == "y"
    assert resolved["HQ_APP_GATE_SYNC"] == "y"
    assert resolved["HQ_APP_GATE_HEARTBEAT"] == "y"
    assert resolved["HQ_APP_GATE_PROVISIONING"] == (
        "y" if tree.syms["HQ_WIFI_PROVISIONING"].str_value == "y" else "n"
    )


def expectations(defconfig: Path):
    """Tokens a negative defconfig requires in the diagnostic."""

    tokens = []
    for line in defconfig.read_text(encoding="utf-8").splitlines():
        if line.startswith("# expect:"):
            tokens.append(line.split(":", 1)[1].strip())
    return tokens


def validate_config(defconfig: Path):
    """Run the Kconfig-level validator on a defconfig."""

    return subprocess.run(
        [sys.executable, str(SCRIPTS_DIR / "validate_config.py"), str(KCONFIG), str(defconfig)],
        capture_output=True,
        text=True,
        check=False,
    )


def configure(defconfig: Path, build_dir: Path):
    """Run the real CMake configure step on a defconfig."""

    return subprocess.run(
        [
            "cmake",
            "-S",
            str(REPO_ROOT),
            "-B",
            str(build_dir),
            f"-DHQ_DEFCONFIG={defconfig}",
            f"-DPYTHON={sys.executable}",
        ],
        capture_output=True,
        text=True,
        check=False,
    )


NEGATIVE_DEFCONFIGS = sorted(NEGATIVE_DIR.glob("*.defconfig"))


def test_negative_defconfigs_exist():
    """The directory documents at least the integration exclusivity cases."""

    names = {defconfig.name for defconfig in NEGATIVE_DEFCONFIGS}

    assert {"two_integrations.defconfig", "two_integrations_non_thingsboard.defconfig"} <= names
    assert "entity_mqtt_without_entity.defconfig" in names
    assert {
        "entity_canopen_without_entity.defconfig",
        "entity_canopen_without_canopen.defconfig",
    } <= names
    # The symbols added for the network model and the lifecycle gates are
    # covered by their own negative cases.
    assert {"network_without_wifi.defconfig", "gate_tls_without_mqtt.defconfig"} <= names
    # Every option of the integration choice is rejected without the transport
    # it publishes on.
    assert {
        "integration_without_mqtt.defconfig",
        "homeassistant_without_mqtt.defconfig",
        "nodered_without_mqtt.defconfig",
    } <= names


@pytest.mark.parametrize("defconfig", NEGATIVE_DEFCONFIGS, ids=lambda path: path.stem)
def test_negative_defconfig_is_rejected(defconfig, tmp_path):
    """Every forbidden combination fails the configure step naming its cause."""

    tokens = expectations(defconfig)
    assert tokens, f"{defconfig.name} declares no '# expect:' token"

    result = validate_config(defconfig)
    output = result.stdout + result.stderr

    if result.returncode == 0:
        # A symbol may be well formed in the Kconfig tree and still have no
        # implementation yet (the Ethernet backend of the network service);
        # such a configuration is rejected later, at CMake configure time.
        result = configure(defconfig, tmp_path / "build")
        output = result.stdout + result.stderr

    assert result.returncode != 0, output
    for token in tokens:
        assert token in output, f"{defconfig.name}: '{token}' missing from:\n{output}"
