"""Unit tests for ``tools/check_deps.py``.

Every test builds a small synthetic component tree in ``tmp_path`` so the
behavior of the checker is pinned independently of the state of the real
repository.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, Optional, Sequence

import check_deps
import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]

# Layer matrix used by the synthetic trees.  It has the same shape as the
# shipped tools/layers.yml (a subset of it) so the fixtures stay readable.
LAYERS = """\
version: 1
layers:
  core: {allowed: []}
  hal: {allowed: [core]}
  connectivity: {allowed: [core, hal]}
  integrations: {allowed: [core, connectivity]}
  tools: {allowed: [core]}
components:
  core_a: core
  core_b: core
  hal_a: hal
  net_a: connectivity
  int_a: integrations
  tool_a: tools
"""


def esp_component(name: str, requires: Sequence[str] = (), priv_requires: Sequence[str] = ()) -> str:
    """Return an ``idf_component_register`` description for a fixture."""

    arguments = [f'SRCS "{name}.c"', 'INCLUDE_DIRS "include"']
    if requires:
        arguments.append("REQUIRES " + " ".join(requires))
    if priv_requires:
        arguments.append("PRIV_REQUIRES " + " ".join(priv_requires))
    return "idf_component_register(\n  " + "\n  ".join(arguments) + "\n)\n"


def write(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")


@dataclass
class Tree:
    """A synthetic repository root."""

    root: Path

    @classmethod
    def create(cls, tmp_path: Path) -> "Tree":
        root = tmp_path / "repo"
        root.mkdir()
        return cls(root=root)

    def layers(self, content: str = LAYERS) -> None:
        write(self.root / "tools" / "layers.yml", content)

    def component(
        self,
        name: str,
        cmake: str,
        files: Optional[Dict[str, str]] = None,
    ) -> None:
        directory = self.root / "src" / name
        write(directory / "CMakeLists.txt", cmake)
        for relative, content in (files or {}).items():
            write(directory / relative, content)

    def publish(
        self,
        name: str,
        requires: Sequence[str] = (),
        priv_requires: Sequence[str] = (),
        source: Optional[str] = None,
        extra_files: Optional[Dict[str, str]] = None,
    ) -> None:
        """Create a component exporting ``include/<name>.h``."""

        files = {
            f"include/{name}.h": "#pragma once\n",
            f"{name}.c": source if source is not None else f'#include "{name}.h"\n',
        }
        files.update(extra_files or {})
        self.component(
            name,
            esp_component(name, requires=requires, priv_requires=priv_requires),
            files,
        )

    def run(self, *arguments: str) -> int:
        return check_deps.main(["--root", str(self.root), *arguments])

    def analyze(self) -> check_deps.Analysis:
        return check_deps.analyze(root=self.root)


# ---------------------------------------------------------------------------
# CMake parsing
# ---------------------------------------------------------------------------


def test_parse_requires_and_priv_requires() -> None:
    info = check_deps.parse_cmake(
        """
        idf_component_register(
            SRCS "a.c"
            INCLUDE_DIRS "include"
            REQUIRES core_a hal_a
            PRIV_REQUIRES esp_timer
        )
        """
    )

    assert info.registers_component is True
    assert info.declared == {"core_a", "hal_a", "esp_timer"}


def test_parse_expands_set_and_list_append_variables() -> None:
    info = check_deps.parse_cmake(
        """
        set(DEPS core_a core_b)
        list(APPEND DEPS hal_a)
        if(ESP_PLATFORM)
          idf_component_register(SRCS "a.c" REQUIRES ${DEPS})
        endif()
        """
    )

    assert info.declared == {"core_a", "core_b", "hal_a"}


def test_parse_posix_target_link_libraries() -> None:
    info = check_deps.parse_cmake(
        """
        add_library(hq_core_a STATIC "a.c")
        target_include_directories(hq_core_a PUBLIC "include")
        target_link_libraries(hq_core_a PUBLIC hq_core_b PRIVATE hq_hal_a)
        """
    )

    assert info.targets == ["hq_core_a"]
    assert info.declared == {"hq_core_b", "hq_hal_a"}


def test_parse_ignores_comments() -> None:
    info = check_deps.parse_cmake(
        """
        # REQUIRES commented_out
        idf_component_register(SRCS "a.c" REQUIRES core_a)
        """
    )

    assert info.declared == {"core_a"}


def test_normalize_name_accepts_posix_prefix() -> None:
    assert check_deps.normalize_name("hq_osal") == "osal"
    assert check_deps.normalize_name("osal") == "osal"
    assert check_deps.normalize_name("HQ_App_Services") == "app_services"


# ---------------------------------------------------------------------------
# Clean trees
# ---------------------------------------------------------------------------


def test_clean_tree_has_no_violations(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_b")
    tree.publish("hal_a", requires=["core_b"])
    tree.publish("net_a", requires=["core_b", "hal_a"])
    tree.publish("int_a", requires=["net_a"])

    assert tree.run("--report") == 0
    output = capsys.readouterr().out
    assert "Cycles (0)" in output
    assert "Undeclared includes (0)" in output
    assert "Layer violations (0)" in output
    assert "Warnings (0)" in output


def test_declared_private_include_is_not_a_violation(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a")
    tree.publish(
        "core_b",
        priv_requires=["core_a"],
        source='#include "core_a.h"\n',
    )

    analysis = tree.analyze()

    assert analysis.include_edges["core_b"]["core_a"].directive == "core_a.h"
    assert analysis.violations == []


def test_own_headers_and_system_headers_are_ignored(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish(
        "core_a",
        source=(
            '#include "core_a.h"\n'
            "#include <stdio.h>\n"
            '#include "third_party_header.h"\n'
        ),
        extra_files={"include/core_a.h": "#pragma once\n"},
    )

    assert tree.analyze().violations == []


# ---------------------------------------------------------------------------
# Cycles
# ---------------------------------------------------------------------------


def test_cycle_is_detected(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a", requires=["core_b"])
    tree.publish("core_b", requires=["core_a"])

    analysis = tree.analyze()

    cycles = [violation for violation in analysis.violations if violation.kind == "cycle"]
    assert len(cycles) == 1
    assert cycles[0].message == "core_a -> core_b -> core_a"


def test_cycle_in_strict_mode_fails(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a", requires=["core_b"])
    tree.publish("core_b", requires=["core_a"])

    assert tree.run("--strict") == 1
    assert "core_a -> core_b -> core_a" in capsys.readouterr().out


def test_three_component_cycle_is_detected(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a", requires=["hal_a"])
    tree.publish("hal_a", requires=["net_a"])
    tree.publish("net_a", requires=["core_a"])

    cycles = [v for v in tree.analyze().violations if v.kind == "cycle"]

    assert len(cycles) == 1
    assert cycles[0].message == "core_a -> hal_a -> net_a -> core_a"


# ---------------------------------------------------------------------------
# Undeclared includes
# ---------------------------------------------------------------------------


def test_include_without_requires_is_reported(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a")
    tree.publish("core_b", source='#include "core_a.h"\n')

    analysis = tree.analyze()

    includes = [v for v in analysis.violations if v.kind == "include"]
    assert len(includes) == 1
    assert includes[0].message.startswith("core_b -> core_a:")
    assert "src/core_b/core_b.c:1" in includes[0].message
    assert "not declared in REQUIRES/PRIV_REQUIRES" in includes[0].message


def test_include_with_path_is_resolved(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a")
    tree.publish("core_b", source='#include "include/core_a.h"\n')

    analysis = tree.analyze()

    assert [v.kind for v in analysis.violations] == ["include"]


def _third_party_tree(tmp_path: Path) -> Tree:
    """core_a builds third_party/vendor_lib; its header is not below src/."""

    tree = Tree.create(tmp_path)
    tree.layers()
    write(tree.root / "third_party" / "vendor_lib" / "vendor_lib.h", "#pragma once\n")
    tree.component(
        "core_a",
        esp_component("core_a").replace(
            'SRCS "core_a.c"',
            'SRCS "core_a.c" "${CMAKE_CURRENT_LIST_DIR}/../../third_party/vendor_lib/vendor_lib.c"',
        ),
        {"include/core_a.h": "#pragma once\n", "core_a.c": '#include "vendor_lib.h"\n'},
    )
    return tree


def test_third_party_header_exposed_by_component_requires_declaration(tmp_path: Path) -> None:
    tree = _third_party_tree(tmp_path)
    tree.publish("core_b", source='#include "vendor_lib.h"\n')

    includes = [v for v in tree.analyze().violations if v.kind == "include"]

    assert len(includes) == 1
    assert includes[0].message.startswith("core_b -> core_a:")


def test_third_party_header_with_declared_component_is_clean(tmp_path: Path) -> None:
    tree = _third_party_tree(tmp_path)
    tree.publish("core_b", priv_requires=["core_a"], source='#include "vendor_lib.h"\n')

    assert tree.analyze().violations == []


def test_third_party_header_of_unnamed_tree_is_ignored(tmp_path: Path) -> None:
    tree = _third_party_tree(tmp_path)
    write(tree.root / "third_party" / "other" / "other.h", "#pragma once\n")
    tree.publish("core_b", source='#include "other.h"\n')

    assert tree.analyze().violations == []


def test_include_declared_only_in_posix_branch_is_accepted(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a")
    tree.component(
        "core_b",
        """
        if(ESP_PLATFORM)
          idf_component_register(SRCS "core_b.c" REQUIRES core_a)
        else()
          add_library(hq_core_b STATIC "core_b.c")
          target_link_libraries(hq_core_b PUBLIC hq_core_a)
        endif()
        """,
        {"core_b.c": '#include "core_a.h"\n', "include/core_b.h": "#pragma once\n"},
    )

    assert tree.analyze().violations == []


# ---------------------------------------------------------------------------
# Layer matrix
# ---------------------------------------------------------------------------


def test_upward_layer_dependency_is_reported(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("net_a")
    tree.publish("core_a", requires=["net_a"])

    layers = [v for v in tree.analyze().violations if v.kind == "layer"]

    assert len(layers) == 1
    assert layers[0].message == (
        "core_a -> net_a: layer 'core' may not depend on layer 'connectivity'"
    )


def test_downward_layer_dependency_is_accepted(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("net_a", requires=["core_a"])
    tree.publish("core_a")
    tree.publish("int_a", requires=["net_a", "core_a"])

    assert tree.analyze().violations == []


def test_same_layer_dependency_is_accepted(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a", requires=["core_b"])
    tree.publish("core_b")

    assert tree.analyze().violations == []


def test_include_derived_layer_violation_is_reported(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("net_a")
    tree.publish(
        "core_a",
        priv_requires=["net_a"],
        source='#include "net_a.h"\n',
    )

    kinds = [v.kind for v in tree.analyze().violations]

    assert kinds == ["layer"]


def test_component_without_layer_is_a_warning(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("mystery")

    assert tree.run("--report") == 0
    output = capsys.readouterr().out
    assert "Warnings (1)" in output
    assert "mystery: no layer assigned" in output


def test_unknown_layer_name_is_a_warning(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers(
        """
        version: 1
        layers:
          core: {allowed: []}
        components:
          core_a: nowhere
        """
    )
    tree.publish("core_a")

    analysis = tree.analyze()

    assert analysis.violations == []
    assert any("unknown layer" in warning for warning in analysis.warnings)


def test_hq_prefix_alias_is_resolved(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a")
    tree.publish("hal_a", requires=["hq_core_a"])

    analysis = tree.analyze()

    assert analysis.declared["hal_a"] == {"core_a"}
    assert analysis.violations == []


def test_wrapper_directory_uses_child_component_name(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a")
    tree.component(
        "hal",
        esp_component("hal", requires=["core_a"])
        + '\nadd_library(hq_hal STATIC "hal.c")\n',
        {"hal.c": '#include "core_a.h"\n', "include/hal.h": "#pragma once\n"},
    )
    write(
        tree.root / "src" / "hal" / "hq_hal" / "CMakeLists.txt",
        "include(${CMAKE_CURRENT_LIST_DIR}/../CMakeLists.txt)\n",
    )

    analysis = tree.analyze()

    assert sorted(component.name for component in analysis.components) == ["core_a", "hq_hal"]
    assert analysis.declared["hq_hal"] == {"core_a"}


# ---------------------------------------------------------------------------
# Modes and configuration errors
# ---------------------------------------------------------------------------


def test_report_mode_exits_zero_even_with_violations(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("net_a")
    tree.publish("core_a", requires=["net_a"])

    assert tree.run() == 0
    output = capsys.readouterr().out
    assert "Report mode: 1 violation(s) found" in output
    assert "core_a -> net_a" in output


def test_strict_mode_exits_one_only_with_violations(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.layers()
    tree.publish("core_a")
    tree.publish("core_b", requires=["core_a"])

    assert tree.run("--strict") == 0

    tree.publish("net_a")
    tree.publish("core_b", requires=["net_a"])
    assert tree.run("--strict") == 1


def test_missing_layer_matrix_is_a_configuration_error(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    tree.publish("core_a")

    assert tree.run("--report") == 2


def test_explicit_layer_matrix_path(tmp_path: Path) -> None:
    tree = Tree.create(tmp_path)
    matrix = tmp_path / "custom-layers.yml"
    write(matrix, LAYERS)
    tree.publish("core_a")

    assert check_deps.main(
        ["--root", str(tree.root), "--layers", str(matrix), "--strict"]
    ) == 0


def test_shipped_layer_matrix_is_valid() -> None:
    matrix = check_deps.load_layers(REPO_ROOT / "tools" / "layers.yml")

    assert matrix.layer_of("osal") == "core"
    assert matrix.layer_of("hq_osal") == "core"
    assert matrix.layer_of("hq_hal") == "hal"
    assert matrix.layer_of("hq_entity") == "domain"
    assert matrix.layer_of("thingsboard") == "integrations"
    assert matrix.layer_of("cmd") == "tools"
    assert matrix.is_layer("connectivity")
    assert "connectivity" not in matrix.allowed["core"]
    assert "core" in matrix.allowed["hal"]


# ---------------------------------------------------------------------------
# No HAL headers in the domain
# ---------------------------------------------------------------------------

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[">]', re.MULTILINE)


def includes_of(path: Path) -> list:
    return [Path(name).name for name in INCLUDE_RE.findall(path.read_text(encoding="utf-8"))]


def test_domain_sources_include_no_hal_header() -> None:
    sources = sorted((REPO_ROOT / "src" / "domain").rglob("*.[ch]"))

    assert sources
    offenders = [
        f"{path.relative_to(REPO_ROOT)}: {name}"
        for path in sources
        for name in includes_of(path)
        if name.startswith("hal_")
    ]
    assert offenders == []


def test_hq_output_header_brings_in_no_hal_header() -> None:
    headers = {path.name: path for path in (REPO_ROOT / "src").rglob("*.h")}
    pending = ["hq_output.h"]
    seen: set = set()

    while pending:
        name = pending.pop()
        if name in seen:
            continue
        seen.add(name)
        if name in headers:
            pending.extend(includes_of(headers[name]))

    assert "hq_output.h" in headers
    assert sorted(name for name in seen if name.startswith("hal_")) == []
