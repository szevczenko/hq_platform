"""Unit tests for the configuration-driven hq_cmd component.

``hq_cmd`` is a diagnostic tool, so its contract is entirely a build-system
contract:

* the component is optional (``HQ_CMD``, disabled by default);
* it has no hard dependency on a module (``hq_wifi``, ``hq_mongoose``,
  ``hq_thingsboard``): every module command is compiled *and* registered only when
  the module is enabled in the configuration, so the command set of an image
  follows the defconfig;
* nothing depends on the tool: the component graph stays acyclic, which
  ``tools/check_deps.py --strict`` proves for the whole repository.

The tests read the real build descriptions (``src/tools/hq_cmd/CMakeLists.txt``,
``src/tools/hq_cmd/hq_cmd_registry.c``), the Kconfig tree and the shipped defconfigs.
They need ``pytest``, ``kconfiglib`` (both hard requirements of the build) and
``PyYAML`` (for ``tools/check_deps.py``).
"""

from __future__ import annotations

import re
from pathlib import Path
from typing import List, Sequence, Set

import check_deps
import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
HQ_CMD_DIR = REPO_ROOT / "src" / "tools" / "hq_cmd"
HQ_CMD_CMAKE = HQ_CMD_DIR / "CMakeLists.txt"
HQ_CMD_REGISTRY = HQ_CMD_DIR / "hq_cmd_registry.c"
KCONFIG = REPO_ROOT / "Kconfig"
DEFCONFIG_DIR = REPO_ROOT / "defconfig"

#: Module command -> the Kconfig symbol that owns it.
MODULE_COMMANDS = {
    "hq_wifi": "HQ_WIFI",
    "hq_mqtt": "HQ_MQTT",
    "hq_thingsboard": "HQ_THINGSBOARD",
}

#: Commands that only use the platform core and are always compiled in.
CORE_COMMANDS = ("hq_cmd_hello.c", "hq_cmd_fs.c")

_IF_RE = re.compile(r"^\s*(if|elseif|else|endif)\s*\((.*)\)\s*$")


# ---------------------------------------------------------------------------
# CMake helpers
# ---------------------------------------------------------------------------


def unstripped_lines(path: Path) -> List[str]:
    """Lines of the file with comments removed (``#`` starts a comment)."""

    lines = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0]
        lines.append(line)
    return lines


def active_conditions(path: Path) -> List[Set[str]]:
    """Per line, the set of ``if()`` conditions the line is nested in.

    ``if(CONFIG_HQ_WIFI)`` contributes ``CONFIG_HQ_WIFI``; ``else()`` of such a
    block contributes ``!CONFIG_HQ_WIFI`` so a line under ``else()`` is never
    mistaken for a line inside the enabled branch.
    """

    conditions: List[Set[str]] = []
    stack: List[str] = []
    for line in unstripped_lines(path):
        match = _IF_RE.match(line)
        active = set(stack)
        if match:
            keyword, expression = match.group(1), match.group(2).strip()
            if keyword == "if":
                stack.append(expression)
            elif keyword == "elseif":
                if stack:
                    stack[-1] = expression
            elif keyword == "else":
                if stack:
                    stack[-1] = "!" + stack[-1]
            elif keyword == "endif":
                if stack:
                    stack.pop()
            active = set(stack)
        conditions.append(active)
    return conditions


def occurrences(path: Path, needle: str) -> List[Set[str]]:
    """The enclosing conditions of every line that contains ``needle``."""

    return [
        conditions
        for line, conditions in zip(unstripped_lines(path), active_conditions(path))
        if needle in line
    ]


# ---------------------------------------------------------------------------
# Component identity
# ---------------------------------------------------------------------------


def test_component_renamed_to_hq_cmd() -> None:
    """The component lives in src/tools/hq_cmd; the old src/cmd tree is gone."""

    assert HQ_CMD_DIR.is_dir()
    assert not (REPO_ROOT / "src" / "cmd").exists()
    assert (HQ_CMD_CMAKE).is_file()
    assert (HQ_CMD_DIR / "Kconfig").is_file()
    # The ESP-IDF component name is the directory basename, the POSIX library
    # is the same name: there is exactly one component name to remember.
    assert "add_library(hq_cmd STATIC" in HQ_CMD_CMAKE.read_text(encoding="utf-8")
    assert "source \"src/tools/hq_cmd/Kconfig\"" in KCONFIG.read_text(encoding="utf-8")
    registry = (REPO_ROOT / "cmake" / "hq_components.cmake").read_text(encoding="utf-8")
    assert re.search(r"hq_register_component\(\s*hq_cmd\s+DIR\s+src/tools/hq_cmd\s+.*SYMBOL HQ_CMD", registry)


# ---------------------------------------------------------------------------
# No hard dependency on a module
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("module,symbol", sorted(MODULE_COMMANDS.items()))
def test_module_dependency_is_configuration_gated(module: str, symbol: str) -> None:
    """A module enters the hq_cmd build only through its Kconfig symbol."""

    found = occurrences(HQ_CMD_CMAKE, module)
    assert found, f"src/tools/hq_cmd/CMakeLists.txt never mentions '{module}'"
    for conditions in found:
        assert f"CONFIG_{symbol}" in conditions, (
            f"'{module}' is referenced outside an if(CONFIG_{symbol}) block"
        )


def test_mongoose_is_not_a_dependency() -> None:
    """The CLI talks to hq_mqtt, never to the Mongoose transport directly."""

    for path in (HQ_CMD_CMAKE, HQ_CMD_REGISTRY):
        assert "mongoose" not in path.read_text(encoding="utf-8")


def test_core_commands_are_unconditional() -> None:
    """The core commands are compiled and registered in every hq_cmd image."""

    text = HQ_CMD_CMAKE.read_text(encoding="utf-8")
    for core in CORE_COMMANDS:
        assert core in text

    # The only unconditional dependency is the platform core; every module
    # dependency is added inside its own Kconfig gate.
    assert "set(CMD_DEPENDENCIES hq_osal)" in text
    appended = occurrences(HQ_CMD_CMAKE, "list(APPEND CMD_DEPENDENCIES")
    assert appended, "no module dependency is added"
    assert all(conditions for conditions in appended), (
        "every additional dependency must be configuration gated"
    )


# ---------------------------------------------------------------------------
# Registration table
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("module,symbol", sorted(MODULE_COMMANDS.items()))
def test_module_provider_is_registered_under_its_symbol(module: str, symbol: str) -> None:
    """The registry calls a module provider only inside its own #if block."""

    register_function = {
        "hq_wifi": "hq_cmd_wifi_register",
        "hq_mqtt": "hq_cmd_mqtt_register",
        "hq_thingsboard": "hq_cmd_tb_register",
    }[module]

    lines = HQ_CMD_REGISTRY.read_text(encoding="utf-8").splitlines()
    calls = [
        index
        for index, line in enumerate(lines)
        if re.search(rf"\b{register_function}\s*\(\s*\)\s*;", line)
    ]
    assert calls, f"{register_function}() is never called"

    for index in calls:
        guard = None
        for previous in range(index - 1, -1, -1):
            stripped = lines[previous].strip()
            if stripped.startswith("#if "):
                guard = stripped[len("#if "):].strip()
                break
            if stripped.startswith("#endif"):
                break
        assert guard == f"CONFIG_{symbol}", (
            f"{register_function}() must be guarded by '#if CONFIG_{symbol}'"
        )


def test_core_providers_are_always_registered() -> None:
    """hello and fs are registered without any configuration guard."""

    text = HQ_CMD_REGISTRY.read_text(encoding="utf-8")
    assert "hq_cmd_hello_register();" in text
    assert "hq_cmd_fs_register();" in text


# ---------------------------------------------------------------------------
# Kconfig: HQ_CMD is an optional symbol
# ---------------------------------------------------------------------------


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


def load_profile(name: str):
    """The Kconfig tree evaluated with the given profile."""

    kconfiglib = pytest.importorskip("kconfiglib")
    tree = kconfiglib.Kconfig(str(KCONFIG))
    tree.load_config(str(DEFCONFIG_DIR / f"{name}.defconfig"))
    return tree


def test_hq_cmd_is_disabled_by_default() -> None:
    """A configuration that does not request the CLI has no CLI."""

    kconfiglib = pytest.importorskip("kconfiglib")
    tree = kconfiglib.Kconfig(str(KCONFIG))

    assert tree.syms["HQ_CMD"].str_value == "n"
    # The tool depends on the platform core only; the module commands follow
    # their own symbols, not a dependency of the CLI.
    dependencies = expression_names(tree.syms["HQ_CMD"].direct_dep)
    assert "HQ_OSAL" in dependencies
    assert not dependencies & {"HQ_WIFI", "HQ_MQTT", "HQ_THINGSBOARD", "HQ_MONGOOSE"}


@pytest.mark.parametrize("profile", ["posix", "posix_minimal", "posix_provisioning", "esp", "esp_provisioning"])
def test_examples_and_dev_profiles_enable_the_cli(profile: str) -> None:
    """The documented test/example profiles keep the CLI."""

    assert load_profile(profile).syms["HQ_CMD"].str_value == "y"


def test_production_like_profile_has_no_cli() -> None:
    """The no-network profile is production-like: no shell in the image."""

    assert load_profile("posix_no_net").syms["HQ_CMD"].str_value == "n"


@pytest.mark.parametrize("profile", ["posix_core_only", "esp_core_only"])
def test_core_only_profile_builds_the_cli_without_modules(profile: str) -> None:
    """The reference core-only images: CLI enabled, no module behind it."""

    tree = load_profile(profile)
    resolved = {
        name: tree.syms[name].str_value
        for name in (
            "HQ_CMD",
            "HQ_WIFI",
            "HQ_MONGOOSE",
            "HQ_MQTT",
            "HQ_THINGSBOARD",
            "HQ_NET",
        )
    }

    assert resolved == {
        "HQ_CMD": "y",
        "HQ_WIFI": "n",
        "HQ_MONGOOSE": "n",
        "HQ_MQTT": "n",
        "HQ_THINGSBOARD": "n",
        "HQ_NET": "n",
    }


# ---------------------------------------------------------------------------
# Layer matrix: the tool is a leaf
# ---------------------------------------------------------------------------


def test_hq_cmd_is_a_tool() -> None:
    matrix = check_deps.load_layers(REPO_ROOT / "tools" / "layers.yml")

    assert matrix.layer_of("hq_cmd") == "tools"


def test_no_layer_depends_on_tools() -> None:
    """hq_cmd may depend on every layer, nothing may depend on hq_cmd."""

    matrix = check_deps.load_layers(REPO_ROOT / "tools" / "layers.yml")

    for layer, allowed in matrix.allowed.items():
        if layer == "tools":
            continue
        assert "tools" not in allowed, f"layer '{layer}' may not depend on tools"


def test_repository_has_no_dependency_violations() -> None:
    """The shipped tree satisfies the matrix (DoD of the migration)."""

    analysis = check_deps.analyze(root=REPO_ROOT)

    assert [violation.message for violation in analysis.violations] == []
    assert any(component.name == "hq_cmd" for component in analysis.components)
