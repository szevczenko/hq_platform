"""Tests for per-profile ESP-IDF target selection."""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
TARGET_PARSER = REPO_ROOT / "scripts" / "profile_targets.sh"
IMAGE_SIZE_REPORT = REPO_ROOT / "scripts" / "image_size_report.sh"


def parse_targets(defconfig: Path, idf_target: str | None = None) -> list[str]:
    env = os.environ.copy()
    env.pop("IDF_TARGET", None)
    if idf_target is not None:
        env["IDF_TARGET"] = idf_target

    result = subprocess.run(
        [
            "bash",
            "-c",
            'source "$1"\nprofile_idf_targets "$2"',
            "profile-targets-test",
            str(TARGET_PARSER),
            str(defconfig),
        ],
        cwd=REPO_ROOT,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )

    assert result.returncode == 0, result.stderr
    return result.stdout.splitlines()


def test_listed_targets_override_idf_target(tmp_path: Path) -> None:
    defconfig = tmp_path / "esp.defconfig"
    defconfig.write_text(
        "# hq-idf-targets: esp32 esp32s3 esp32c6\n"
        "CONFIG_HQ_PLATFORM_ESP=y\n",
        encoding="utf-8",
    )

    assert parse_targets(defconfig, idf_target="esp32h2") == [
        "esp32",
        "esp32s3",
        "esp32c6",
    ]


@pytest.mark.parametrize(
    ("contents", "idf_target", "expected"),
    [
        ("CONFIG_HQ_PLATFORM_ESP=y\n", None, ["esp32"]),
        ("CONFIG_HQ_PLATFORM_ESP=y\n", "esp32s3", ["esp32s3"]),
        ("# hq-idf-targets:\n", None, ["esp32"]),
    ],
)
def test_missing_or_empty_target_list_uses_fallback(
    tmp_path: Path,
    contents: str,
    idf_target: str | None,
    expected: list[str],
) -> None:
    defconfig = tmp_path / "esp.defconfig"
    defconfig.write_text(contents, encoding="utf-8")

    assert parse_targets(defconfig, idf_target=idf_target) == expected


def test_target_parser_normalizes_whitespace_and_ignores_other_comments(
    tmp_path: Path,
) -> None:
    defconfig = tmp_path / "esp.defconfig"
    defconfig.write_text(
        "  #  hq-idf-targets:\tesp32s3   esp32c6  \n"
        "# hq-idf-targets-extra: esp32h2\n",
        encoding="utf-8",
    )

    assert parse_targets(defconfig) == ["esp32s3", "esp32c6"]


def test_image_size_report_reads_target_specific_builds(tmp_path: Path) -> None:
    for profile, size in (("esp_core_only", 1024), ("smart_home_wifi", 2048)):
        build_dir = tmp_path / f"{profile}_esp32s3"
        build_dir.mkdir()
        (build_dir / "hq_platform.bin").write_bytes(b"\0" * size)

    env = os.environ.copy()
    env["HQ_PROFILE_BUILD_DIR"] = str(tmp_path)
    env["IDF_TARGET"] = "esp32s3"
    result = subprocess.run(
        ["bash", str(IMAGE_SIZE_REPORT)],
        cwd=REPO_ROOT,
        env=env,
        capture_output=True,
        text=True,
        check=False,
    )

    assert result.returncode == 0, result.stdout + result.stderr
    assert "esp_core_only_esp32s3/hq_platform.bin" in result.stdout
    assert "smart_home_wifi_esp32s3/hq_platform.bin" in result.stdout


def project_defconfig(project_dir: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [
            "bash",
            "-c",
            'source "$1"\nproject_defconfig "$2" "$3"',
            "project-defconfig-test",
            str(TARGET_PARSER),
            str(project_dir),
            str(REPO_ROOT),
        ],
        capture_output=True,
        text=True,
        check=False,
    )


@pytest.mark.parametrize(
    ("project", "defconfig", "targets"),
    [
        ("node", "escape_room_node_esp", ["esp32", "esp32s3", "esp32c6"]),
        ("mqtt_node", "escape_room_node_mqtt_esp", ["esp32", "esp32s3", "esp32c6"]),
        ("gateway", "escape_room_gateway_esp", ["esp32", "esp32s3"]),
    ],
)
def test_escape_room_project_targets_come_from_its_defconfig(
    project: str, defconfig: str, targets: list[str]
) -> None:
    result = project_defconfig(REPO_ROOT / "examples" / "escape_room" / "esp" / project)

    assert result.returncode == 0, result.stderr
    path = Path(result.stdout.strip())
    assert path == REPO_ROOT / "defconfig" / f"{defconfig}.defconfig"
    assert parse_targets(path) == targets


@pytest.mark.parametrize(
    "contents",
    ["project(demo)\n", 'set(HQ_DEFCONFIG "${HQ_REPO_ROOT}/defconfig/none")\n'],
)
def test_project_without_a_defconfig_is_an_error(tmp_path: Path, contents: str) -> None:
    (tmp_path / "CMakeLists.txt").write_text(contents, encoding="utf-8")

    assert project_defconfig(tmp_path).returncode != 0
