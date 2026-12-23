"""Contract tests for the core-only profiles and the strict dependency gate.

The migration plan (``docs/archive/MIGRATION_PLAN.md``, M2 exit criterion)
adds two build-system contracts:

* ``defconfig/posix_core_only.defconfig`` and
  ``defconfig/esp_core_only.defconfig`` contain the platform core only —
  ``hq_osal``, ``hq_storage``, ``hq_app_services``, ``hq_hal``, ``hq_input``,
  ``hq_output`` — plus the diagnostic CLI ``hq_cmd``, and no connectivity component at all;
* ``tools/check_deps.py`` runs in blocking mode (``--strict``) in
  ``scripts/check_profiles.sh`` and in CI, so the layer matrix in
  ``tools/layers.yml`` is a gate and not a report.

The tests read the shipped defconfigs, the Kconfig tree, the gate script and
the CI workflow. They need ``pytest``, ``kconfiglib`` and ``PyYAML`` (all
declared in ``pyproject.toml``).
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

import pytest
import yaml

REPO_ROOT = Path(__file__).resolve().parents[2]
KCONFIG = REPO_ROOT / "Kconfig"
DEFCONFIG_DIR = REPO_ROOT / "defconfig"
CHECK_PROFILES = REPO_ROOT / "scripts" / "check_profiles.sh"
CHECK_DEPS = REPO_ROOT / "tools" / "check_deps.py"
CI_WORKFLOW = REPO_ROOT / ".github" / "workflows" / "build.yml"

#: The seven components a core-only image ships, symbol -> component name.
CORE_COMPONENTS = {
    "HQ_OSAL": "hq_osal",
    "HQ_STORAGE": "hq_storage",
    "HQ_APP_SERVICES": "hq_app_services",
    "HQ_HAL": "hq_hal",
    "HQ_INPUT": "hq_input",
    "HQ_OUTPUT": "hq_output",
    "HQ_CMD": "hq_cmd",
}

#: Every component of a higher layer: a core-only image contains none of them.
HIGHER_LAYER_COMPONENTS = (
    "HQ_WIFI",
    "HQ_MONGOOSE",
    "HQ_NET",
    "HQ_MQTT",
    "HQ_OTA_HTTP",
    "HQ_WIFI_PROVISIONING",
    "HQ_THINGSBOARD",
)

CORE_ONLY_PROFILES = ("posix_core_only", "esp_core_only")

#: ``CONFIG_<SYMBOL>=y`` assignments of a defconfig.
_ENABLED_RE = re.compile(r"^CONFIG_([A-Z0-9_]+)=y$", re.MULTILINE)

#: Symbols a core-only defconfig may enable: the core components, the platform
#: selection, the "no integration" choice and the CLI options (``CMD_*``, not
#: matched above). ``HQ_INTEGRATION_API`` is the header-only integration
#: contract: a non-prompt symbol, always ``y``, it adds no code to the image.
ALLOWED_ENABLED_SYMBOLS = {
    "HQ_OSAL",
    "HQ_STORAGE",
    "HQ_APP_SERVICES",
    "HQ_HAL",
    "HQ_INPUT",
    "HQ_OUTPUT",
    "HQ_CMD",
    "HQ_INTEGRATION_NONE",
    "HQ_PLATFORM_POSIX",
    "HQ_PLATFORM_ESP",
}


#: Domain logic is opt-in. posix_core_only enables it so the gate (which runs
#: ``ctest -L unit`` on that profile) still executes the domain unit tests.
DOMAIN_SYMBOLS_BY_PROFILE = {
    "posix_core_only": {"HQ_LIVENESS", "HQ_PUZZLE"},
    "esp_core_only": set(),
}


def load_profile(name: str):
    """The Kconfig tree evaluated with the given profile."""

    kconfiglib = pytest.importorskip("kconfiglib")
    tree = kconfiglib.Kconfig(str(KCONFIG))
    tree.load_config(str(DEFCONFIG_DIR / f"{name}.defconfig"))
    return tree


def shell_code(path: Path) -> str:
    """The script with comment-only lines removed."""

    lines = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        code = raw.split("#", 1)[0]
        if code.strip():
            lines.append(code)
    return "\n".join(lines)


def workflow_jobs():
    """The CI jobs of the build workflow."""

    return yaml.safe_load(CI_WORKFLOW.read_text(encoding="utf-8"))["jobs"]


def job_runs(job) -> str:
    """All ``run:`` commands of a job, concatenated."""

    return "\n".join(step.get("run") or "" for step in job.get("steps", []))


# ---------------------------------------------------------------------------
# The profiles exist and contain the core only
# ---------------------------------------------------------------------------


@pytest.mark.parametrize("profile", CORE_ONLY_PROFILES)
def test_core_only_profile_exists(profile: str) -> None:
    assert (DEFCONFIG_DIR / f"{profile}.defconfig").is_file()


@pytest.mark.parametrize("profile", CORE_ONLY_PROFILES)
def test_core_only_profile_enables_the_seven_core_components(profile: str) -> None:
    """hq_osal, hq_storage, hq_app_services, hq_hal, hq_input, hq_output and hq_cmd."""

    tree = load_profile(profile)

    enabled = {
        symbol
        for symbol in CORE_COMPONENTS
        if tree.syms[symbol].str_value == "y"
    }

    assert enabled == set(CORE_COMPONENTS)


@pytest.mark.parametrize("profile", CORE_ONLY_PROFILES)
def test_core_only_profile_disables_every_higher_layer_component(profile: str) -> None:
    """No connectivity component, no integration: the profile has no network."""

    tree = load_profile(profile)

    resolved = {
        symbol: tree.syms[symbol].str_value
        for symbol in HIGHER_LAYER_COMPONENTS
    }

    assert resolved == {symbol: "n" for symbol in HIGHER_LAYER_COMPONENTS}


@pytest.mark.parametrize("profile", CORE_ONLY_PROFILES)
def test_core_only_profile_selects_no_integration(profile: str) -> None:
    tree = load_profile(profile)

    assert tree.syms["HQ_INTEGRATION_NONE"].str_value == "y"


@pytest.mark.parametrize("profile", CORE_ONLY_PROFILES)
def test_core_only_defconfig_names_only_core_symbols(profile: str) -> None:
    """The defconfig itself must not request any other component.

    A symbol the Kconfig tree rejects is dropped silently by ``genconfig``;
    scripts/validate_config.py catches that, but the shipped profile must not
    ask for a component outside the core in the first place.
    """

    text = (DEFCONFIG_DIR / f"{profile}.defconfig").read_text(encoding="utf-8")

    unexpected = {
        symbol
        for symbol in _ENABLED_RE.findall(text)
        if symbol.startswith("HQ_")
        and symbol not in ALLOWED_ENABLED_SYMBOLS | DOMAIN_SYMBOLS_BY_PROFILE[profile]
    }

    assert unexpected == set()


@pytest.mark.parametrize("profile", CORE_ONLY_PROFILES)
def test_core_only_profile_keeps_the_platform_selection(profile: str) -> None:
    """posix_core_only is a POSIX image, esp_core_only an ESP-IDF image."""

    tree = load_profile(profile)
    expected = "POSIX" if profile.startswith("posix") else "ESP"

    assert tree.syms[f"HQ_PLATFORM_{expected}"].str_value == "y"


# ---------------------------------------------------------------------------
# Strict dependency gate: scripts/check_profiles.sh and CI
# ---------------------------------------------------------------------------


def test_check_profiles_runs_check_deps_in_strict_mode() -> None:
    code = shell_code(CHECK_PROFILES)

    assert re.search(r"check_deps\.py\"?\s+--strict", code), (
        "scripts/check_profiles.sh must run tools/check_deps.py --strict"
    )
    assert re.search(r"^check_dependency_graph$", code, re.MULTILINE), (
        "the dependency check must be part of the gate"
    )


def test_check_profiles_runs_the_core_tests_of_the_core_only_profiles() -> None:
    code = shell_code(CHECK_PROFILES)

    assert re.search(r"^\s*\*_core_only\.defconfig\)", code, re.MULTILINE), (
        "the core-test step must select the *_core_only profiles"
    )
    assert re.search(r"ctest\b.*-L unit", code), (
        "the gate must run the unit tests of the core-only profiles"
    )


def test_ci_runs_check_deps_in_strict_mode() -> None:
    runs = [job_runs(job) for job in workflow_jobs().values()]

    assert any(re.search(r"check_deps\.py\s+--strict", run) for run in runs), (
        "CI must run tools/check_deps.py --strict"
    )


def test_ci_builds_and_tests_the_core_only_profile() -> None:
    jobs = workflow_jobs()

    matching = [
        job
        for job in jobs.values()
        if "posix_core_only.defconfig" in job_runs(job)
    ]

    assert matching, "no CI job builds defconfig/posix_core_only.defconfig"

    for job in matching:
        runs = job_runs(job)
        assert re.search(r"ctest\b.*-L unit", runs), (
            "the core-only CI job must also run its unit tests"
        )


# ---------------------------------------------------------------------------
# The gate passes for the whole repository
# ---------------------------------------------------------------------------


def test_check_deps_strict_passes_for_the_repository() -> None:
    """Definition of Done: zero violations for the whole tree."""

    result = subprocess.run(
        [sys.executable, str(CHECK_DEPS), "--strict"],
        cwd=str(REPO_ROOT),
        capture_output=True,
        text=True,
    )

    assert result.returncode == 0, result.stdout + result.stderr
    assert "Strict mode: no violations." in result.stdout
