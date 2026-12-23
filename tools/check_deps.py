#!/usr/bin/env python3
"""Dependency architecture checker for the hq_platform repository.

The checker reads the component build descriptions (``REQUIRES`` /
``PRIV_REQUIRES`` of ``idf_component_register`` and the POSIX branch
``target_link_libraries`` calls) together with the ``#include`` directives of
the component sources, builds the component dependency graph and reports:

* dependency cycles between components,
* ``#include`` directives of components that are not declared as a dependency
  (``REQUIRES`` / ``PRIV_REQUIRES``) of the including component,
* layer-matrix violations: ``tools/layers.yml`` maps every component to an
  architectural layer and lists the layers each layer may depend on.  The
  shipped matrix reflects the target state from ``docs/archive/MIGRATION_PLAN.md``.

The dependency graph used for the cycle and layer checks is the union of the
declared dependencies and the dependencies derived from ``#include``
directives.

Component identity
------------------
A component is a directory below ``src/`` whose ``CMakeLists.txt`` registers a
component (``idf_component_register``) or declares a POSIX library
(``add_library``).  Its name is the ESP-IDF component name, i.e. the directory
basename; when a directory only carries the shared build description that is
``include()``-ed by a single child directory (``src/hal`` ->
``src/hal/hq_hal``), the child basename is the component name and the parent
directory provides the sources and headers.  Every component name carries the
``hq_`` prefix and is identical in both build branches (ESP-IDF component name
== POSIX library target), so there is one name per component.  The name is
additionally normalized (lower case, ``-`` -> ``_``, leading ``hq_`` dropped)
before it is compared with the layer matrix, which keeps the lookup
case-insensitive and prefix-insensitive (``hq_osal``, ``osal`` and ``HQ_OSAL``
all describe the same component).

Header lookup
-------------
Every ``.h`` file below a component directory belongs to that component.  An
``#include`` directive is resolved by exact relative path, then by path
suffix, then by unique basename.  Directives that do not resolve to a
component header (system/toolchain/third-party headers, generated files) are
ignored.

One exception: a component whose ``CMakeLists.txt`` names a ``third_party/<dir>``
tree (``hq_mongoose`` -> ``third_party/mongoose``) *exposes* the headers that sit
directly in that directory (``mongoose.h``).  They are owned by that component,
so a consumer must declare it in ``REQUIRES``/``PRIV_REQUIRES`` exactly as if
the header lived below ``src/``.

Modes
-----
``--report`` (default)  print the violations, always exit 0
``--strict``            print the violations, exit 1 when any violation exists

Only the Python standard library and PyYAML are required.
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Sequence, Set, Tuple

try:  # PyYAML is the only third-party dependency of this tool
    import yaml
except ImportError:  # pragma: no cover - exercised only on a broken install
    yaml = None  # type: ignore[assignment]


REPO_ROOT = Path(__file__).resolve().parent.parent

#: Directories that never contain source components (or are not worth scanning).
SKIP_DIRECTORIES = {
    ".git",
    ".venv",
    ".kconfig-venv",
    "__pycache__",
    "build",
    "build_minimal",
    "third_party",
}

_HQ_PREFIX = "hq_"

_CMAKE_COMMENT_RE = re.compile(r"#[^\n]*")
_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
_VARIABLE_RE = re.compile(r"\$\{([A-Za-z_][A-Za-z0-9_]*)\}")

#: Keywords of ``idf_component_register`` that terminate a dependency list.
_CMAKE_KEYWORDS = {
    "SRCS",
    "INCLUDE_DIRS",
    "PRIV_INCLUDE_DIRS",
    "REQUIRES",
    "PRIV_REQUIRES",
    "LDFRAGMENTS",
    "KCONFIG",
    "EMBED_FILES",
    "EMBED_TXTFILES",
    "WHOLE_ARCHIVE",
}

_LINK_KEYWORDS = {"PUBLIC", "PRIVATE", "INTERFACE", "SYSTEM"}


# ---------------------------------------------------------------------------
# Names
# ---------------------------------------------------------------------------


def normalize_name(name: str) -> str:
    """Return the build-system independent form of a component name.

    ``hq_osal`` and ``osal`` describe the same component.  Both build branches
    use the prefixed name, so the leading ``hq_`` is dropped only to keep the
    layer-matrix lookup tolerant of a name written without the prefix.
    """

    normalized = name.strip().lower().replace("-", "_")
    if normalized.startswith(_HQ_PREFIX):
        normalized = normalized[len(_HQ_PREFIX) :]
    return normalized


# ---------------------------------------------------------------------------
# CMake parsing
# ---------------------------------------------------------------------------


def _read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


def _strip_cmake_comments(text: str) -> str:
    return _CMAKE_COMMENT_RE.sub("", text)


def _call_arguments(text: str, start: int) -> str:
    """Return the arguments of a CMake call whose ``(`` ends at ``start``."""

    depth = 1
    index = start
    while index < len(text):
        char = text[index]
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
            if depth == 0:
                return text[start:index]
        index += 1
    return text[start:]


def _tokenize(arguments: str) -> List[str]:
    """Split CMake call arguments into tokens (quotes are stripped)."""

    tokens: List[str] = []
    current: List[str] = []
    quote: Optional[str] = None
    escaped = False
    for char in arguments:
        if escaped:
            current.append(char)
            escaped = False
            continue
        if char == "\\":
            escaped = True
            continue
        if quote is not None:
            if char == quote:
                quote = None
            else:
                current.append(char)
            continue
        if char in ('"', "'"):
            quote = char
            continue
        if char.isspace():
            if current:
                tokens.append("".join(current))
                current = []
            continue
        current.append(char)
    if current:
        tokens.append("".join(current))
    return tokens


def _expand(tokens: Sequence[str], variables: Dict[str, List[str]]) -> List[str]:
    """Expand ``${VAR}`` references and drop unresolved references."""

    expanded = list(tokens)
    for _ in range(8):
        changed = False
        next_round: List[str] = []
        for token in expanded:
            pieces = token.split(";")

            def replace(match: "re.Match[str]") -> str:
                values = variables.get(match.group(1))
                return " ".join(values) if values else ""

            for piece in pieces:
                value = _VARIABLE_RE.sub(replace, piece)
                if value != piece:
                    changed = True
                next_round.extend(value.split())
        expanded = next_round
        if not changed:
            break
    return [token for token in expanded if "$" not in token]


def _collect_variables(text: str) -> Dict[str, List[str]]:
    """Collect ``set(VAR ...)`` / ``list(APPEND VAR ...)`` values in order."""

    variables: Dict[str, List[str]] = {}
    for match in re.finditer(r"\b(set|list)\s*\(", text):
        command = match.group(1)
        arguments = _expand(
            _tokenize(_call_arguments(text, match.end())), variables
        )
        if command == "set":
            if arguments:
                variables[arguments[0]] = arguments[1:]
            continue
        if len(arguments) < 2:
            continue
        operation = arguments[0].upper()
        if operation == "APPEND":
            variables.setdefault(arguments[1], []).extend(arguments[2:])
        elif operation == "REMOVE_ITEM":
            removed = set(arguments[2:])
            variables[arguments[1]] = [
                value for value in variables.get(arguments[1], []) if value not in removed
            ]
    return variables


def _keyword_arguments(tokens: Sequence[str], keywords: Set[str]) -> Set[str]:
    """Return the values of the given ``keywords`` inside an argument list."""

    values: Set[str] = set()
    collecting = False
    for token in tokens:
        if token in keywords:
            collecting = True
            continue
        if token in _CMAKE_KEYWORDS:
            collecting = False
            continue
        if collecting:
            values.add(token)
    return values


@dataclass
class CMakeInfo:
    """Facts extracted from one component ``CMakeLists.txt``."""

    declared: Set[str] = field(default_factory=set)
    targets: List[str] = field(default_factory=list)
    registers_component: bool = False


def parse_cmake(text: str) -> CMakeInfo:
    """Parse the dependency information out of a component CMakeLists."""

    text = _strip_cmake_comments(text)
    variables = _collect_variables(text)
    info = CMakeInfo()

    for match in re.finditer(
        r"\b(idf_component_register|add_library|target_link_libraries)\s*\(", text
    ):
        command = match.group(1)
        arguments = _expand(
            _tokenize(_call_arguments(text, match.end())), variables
        )
        if command == "idf_component_register":
            info.registers_component = True
            info.declared |= _keyword_arguments(
                arguments, {"REQUIRES", "PRIV_REQUIRES"}
            )
        elif command == "add_library":
            if arguments:
                info.targets.append(arguments[0])
        else:  # target_link_libraries
            if len(arguments) > 1:
                info.declared |= {
                    value for value in arguments[1:] if value not in _LINK_KEYWORDS
                }
    return info


# ---------------------------------------------------------------------------
# Component discovery
# ---------------------------------------------------------------------------


@dataclass
class Component:
    """A build component of the repository."""

    name: str
    path: Path
    cmake: Path
    aliases: Set[str] = field(default_factory=set)
    declared: Set[str] = field(default_factory=set)
    headers: List[str] = field(default_factory=list)

    @property
    def normalized(self) -> str:
        return normalize_name(self.name)


def _iter_files(root: Path, suffix: str) -> Iterable[Path]:
    for path in sorted(root.rglob(f"*{suffix}")):
        if not path.is_file():
            continue
        relative = path.relative_to(root)
        if any(part in SKIP_DIRECTORIES for part in relative.parts):
            continue
        yield path


def _included_parent(cmake: Path, parent: Path) -> bool:
    """Return True when ``cmake`` ``include()``s ``parent/CMakeLists.txt``."""

    text = _strip_cmake_comments(_read_text(cmake))
    for match in re.finditer(r"\binclude\s*\(", text):
        for argument in _tokenize(_call_arguments(text, match.end())):
            argument = argument.replace(
                "${CMAKE_CURRENT_LIST_DIR}", str(cmake.parent)
            ).replace("${CMAKE_CURRENT_SOURCE_DIR}", str(cmake.parent))
            if "$" in argument:
                continue
            candidate = Path(argument)
            if not candidate.is_absolute():
                candidate = cmake.parent / candidate
            try:
                if candidate.resolve() == (parent / "CMakeLists.txt").resolve():
                    return True
            except OSError:  # pragma: no cover - defensive
                continue
    return False


def _wrapper_child(directory: Path) -> Optional[Path]:
    """Return the child directory that owns ``directory``'s build description."""

    for cmake in _iter_files(directory, "CMakeLists.txt"):
        if cmake.parent == directory:
            continue
        if _included_parent(cmake, directory):
            return cmake.parent
    return None


_THIRD_PARTY_RE = re.compile(r"third_party/([A-Za-z0-9_.-]+)")


def _exposed_third_party_headers(directory: Path, root: Path) -> List[str]:
    """Top-level headers of the ``third_party/<dir>`` trees the component names."""

    text = _strip_cmake_comments(_read_text(directory / "CMakeLists.txt"))
    headers: Set[str] = set()
    for name in _THIRD_PARTY_RE.findall(text):
        tree = root / "third_party" / name
        if tree.is_dir():
            headers.update(path.name for path in tree.glob("*.h"))
    return sorted(headers)


def discover_components(src_root: Path, root: Path) -> List[Component]:
    """Discover all components below ``src_root``."""

    candidates: Dict[Path, CMakeInfo] = {}
    for cmake in _iter_files(src_root, "CMakeLists.txt"):
        info = parse_cmake(_read_text(cmake))
        if info.registers_component or info.targets:
            candidates[cmake.parent] = info

    components: List[Component] = []
    for directory in sorted(candidates):
        info = candidates[directory]
        wrapper = _wrapper_child(directory)
        if wrapper is not None:
            name = wrapper.name
        elif info.registers_component:
            name = directory.name
        elif info.targets:
            name = info.targets[0]
        else:  # pragma: no cover - unreachable, kept for clarity
            name = directory.name

        component = Component(
            name=name,
            path=directory,
            cmake=directory / "CMakeLists.txt",
            declared=set(info.declared),
        )
        component.aliases.add(normalize_name(name))
        component.aliases.add(normalize_name(directory.name))
        for target in info.targets:
            component.aliases.add(normalize_name(target))
        component.headers = [
            _relative_posix(path, directory)
            for path in _iter_files(directory, ".h")
        ]
        component.headers.extend(
            _exposed_third_party_headers(directory, root)
        )
        components.append(component)

    return _resolve_duplicate_names(components)


def _relative_posix(path: Path, root: Path) -> str:
    try:
        return path.relative_to(root).as_posix()
    except ValueError:  # pragma: no cover - defensive
        return path.as_posix()


def _resolve_duplicate_names(components: List[Component]) -> List[Component]:
    """Merge components that end up with the same normalized name."""

    merged: Dict[str, Component] = {}
    for component in components:
        key = component.normalized
        if key in merged:
            existing = merged[key]
            existing.declared |= component.declared
            existing.aliases |= component.aliases
            existing.headers.extend(component.headers)
        else:
            merged[key] = component
    return [merged[key] for key in sorted(merged)]


def alias_map(components: Sequence[Component]) -> Dict[str, str]:
    """Map every accepted component spelling to the canonical name."""

    mapping: Dict[str, str] = {}
    for component in components:
        for alias in sorted(component.aliases):
            mapping.setdefault(alias, component.name)
        mapping.setdefault(component.normalized, component.name)
    return mapping


def resolve_dependencies(
    components: Sequence[Component],
) -> Dict[str, Set[str]]:
    """Return ``component -> declared components`` (self references removed)."""

    aliases = alias_map(components)
    graph: Dict[str, Set[str]] = {component.name: set() for component in components}
    for component in components:
        for token in sorted(component.declared):
            target_name = aliases.get(normalize_name(token))
            if target_name is None or target_name == component.name:
                continue
            graph[component.name].add(target_name)
    return graph


# ---------------------------------------------------------------------------
# Include parsing
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class IncludeSite:
    path: str
    line: int
    directive: str


def scan_includes(components: Sequence[Component], root: Path) -> List[Tuple[str, str, IncludeSite]]:
    """Return ``(source component, target component, site)`` include edges."""

    headers: List[Tuple[str, str]] = []
    for component in components:
        for header in component.headers:
            headers.append((header, component.name))

    by_basename: Dict[str, Set[str]] = {}
    for header, owner in headers:
        by_basename.setdefault(header.rsplit("/", 1)[-1], set()).add(owner)

    edges: List[Tuple[str, str, IncludeSite]] = []
    for component in components:
        for source in _iter_files(component.path, ".c"):
            edges.extend(
                _scan_file(source, component, root, headers, by_basename)
            )
        for source in _iter_files(component.path, ".h"):
            edges.extend(
                _scan_file(source, component, root, headers, by_basename)
            )
    return edges


def _scan_file(
    path: Path,
    component: Component,
    root: Path,
    headers: Sequence[Tuple[str, str]],
    by_basename: Dict[str, Set[str]],
) -> List[Tuple[str, str, IncludeSite]]:
    edges: List[Tuple[str, str, IncludeSite]] = []
    for number, line in enumerate(_read_text(path).splitlines(), start=1):
        match = _INCLUDE_RE.match(line)
        if match is None:
            continue
        target = _resolve_header(match.group(1), headers, by_basename)
        if target is None or target == component.name:
            continue
        site = IncludeSite(
            path=_relative_posix(path, root),
            line=number,
            directive=match.group(1),
        )
        edges.append((component.name, target, site))
    return edges


def _resolve_header(
    directive: str,
    headers: Sequence[Tuple[str, str]],
    by_basename: Dict[str, Set[str]],
) -> Optional[str]:
    include = directive.strip().replace("\\", "/")
    while include.startswith("./"):
        include = include[2:]
    if not include:
        return None

    exact = {owner for header, owner in headers if header == include}
    if len(exact) == 1:
        return exact.pop()

    suffix = "/" + include
    trailed = {owner for header, owner in headers if header.endswith(suffix)}
    if len(trailed) == 1:
        return trailed.pop()

    basename = include.rsplit("/", 1)[-1]
    candidates = by_basename.get(basename, set())
    if len(candidates) == 1:
        return next(iter(candidates))
    return None


# ---------------------------------------------------------------------------
# Cycles
# ---------------------------------------------------------------------------


def find_cycles(graph: Dict[str, Set[str]]) -> List[List[str]]:
    """Return the elementary cycles of ``graph`` (canonical rotation)."""

    cycles: Set[Tuple[str, ...]] = set()
    path: List[str] = []
    in_path: Set[str] = set()

    def visit(node: str) -> None:
        path.append(node)
        in_path.add(node)
        for neighbour in sorted(graph.get(node, ())):
            if neighbour in in_path:
                start = path.index(neighbour)
                cycle = path[start:]
                pivot = cycle.index(min(cycle))
                canonical = tuple(cycle[pivot:] + cycle[:pivot])
                cycles.add(canonical)
            elif neighbour not in path:
                visit(neighbour)
        path.pop()
        in_path.discard(node)

    for node in sorted(graph):
        visit(node)
    return [list(cycle) for cycle in sorted(cycles)]


# ---------------------------------------------------------------------------
# Layer matrix
# ---------------------------------------------------------------------------


class LayerFileError(RuntimeError):
    """Raised when ``layers.yml`` is missing or malformed."""


@dataclass
class LayerMatrix:
    allowed: Dict[str, Set[str]] = field(default_factory=dict)
    components: Dict[str, str] = field(default_factory=dict)

    def layer_of(self, component: str) -> Optional[str]:
        return self.components.get(normalize_name(component))

    def is_layer(self, name: str) -> bool:
        return name in self.allowed


def load_layers(path: Path) -> LayerMatrix:
    if yaml is None:
        raise LayerFileError(
            "PyYAML is required to read the layer matrix; install it with "
            "'pip install pyyaml'"
        )
    if not path.is_file():
        raise LayerFileError(f"layer matrix not found: {path}")
    try:
        document = yaml.safe_load(_read_text(path)) or {}
    except yaml.YAMLError as error:  # pragma: no cover - malformed file
        raise LayerFileError(f"cannot parse {path}: {error}") from error
    if not isinstance(document, dict):
        raise LayerFileError(f"{path}: top level must be a mapping")

    raw_layers = document.get("layers") or {}
    if not isinstance(raw_layers, dict):
        raise LayerFileError(f"{path}: 'layers' must be a mapping")

    matrix = LayerMatrix()
    for layer, definition in raw_layers.items():
        if isinstance(definition, dict):
            allowed = definition.get("allowed") or []
        elif isinstance(definition, list):
            allowed = definition
        elif definition is None:
            allowed = []
        else:
            raise LayerFileError(
                f"{path}: layer '{layer}' must be a list or a mapping with 'allowed'"
            )
        matrix.allowed[str(layer)] = {str(value) for value in allowed}

    raw_components = document.get("components") or {}
    if not isinstance(raw_components, dict):
        raise LayerFileError(f"{path}: 'components' must be a mapping")
    for component, layer in raw_components.items():
        matrix.components[normalize_name(str(component))] = str(layer)
    return matrix


# ---------------------------------------------------------------------------
# Analysis
# ---------------------------------------------------------------------------


@dataclass
class Violation:
    kind: str
    message: str
    source: str = ""
    target: str = ""

    def sort_key(self) -> Tuple[str, str, str, str]:
        return (self.kind, self.source, self.target, self.message)


@dataclass
class Analysis:
    root: Path
    components: List[Component]
    declared: Dict[str, Set[str]] = field(default_factory=dict)
    include_edges: Dict[str, Dict[str, IncludeSite]] = field(default_factory=dict)
    violations: List[Violation] = field(default_factory=list)
    warnings: List[str] = field(default_factory=list)

    @property
    def dependencies(self) -> Dict[str, Set[str]]:
        graph = {name: set(deps) for name, deps in self.declared.items()}
        for source, targets in self.include_edges.items():
            graph.setdefault(source, set()).update(targets)
        return graph

    @property
    def has_violations(self) -> bool:
        return bool(self.violations)


def merge_layers(base: LayerMatrix, extra: LayerMatrix) -> LayerMatrix:
    """Add the layers and components of a product matrix to the platform one.

    A product may add layers and place its own components, but it may not
    redefine a platform layer or re-place a platform component: the platform
    rules must hold unchanged.
    """

    for layer in extra.allowed:
        if layer in base.allowed:
            raise LayerFileError(f"product layer file redefines platform layer '{layer}'")
    for component in extra.components:
        if component in base.components:
            raise LayerFileError(
                f"product layer file re-places platform component '{component}'"
            )
    merged = LayerMatrix(
        allowed={name: set(deps) for name, deps in base.allowed.items()},
        components=dict(base.components),
    )
    merged.allowed.update({name: set(deps) for name, deps in extra.allowed.items()})
    merged.components.update(extra.components)
    return merged


def analyze(
    root: Path,
    src: str = "src",
    layers: Optional[Path] = None,
    extra_src: Sequence[Path] = (),
    extra_layers: Optional[Path] = None,
) -> Analysis:
    """Run all checks and return the collected violations.

    ``extra_src`` lists product source directories (outside the platform
    tree) analysed together with the platform; ``extra_layers`` is the
    product's layer file, merged into the platform matrix (see
    :func:`merge_layers`). No platform component may depend on a product
    component: the platform layers do not list the product layer.
    """

    root = root.resolve()
    src_root = (root / src).resolve()
    if not src_root.is_dir():
        raise SystemExit(f"check_deps: source directory not found: {src_root}")

    layers_path = layers if layers is not None else root / "tools" / "layers.yml"
    matrix = load_layers(Path(layers_path))
    if extra_layers is not None:
        matrix = merge_layers(matrix, load_layers(Path(extra_layers)))

    components = discover_components(src_root, root)
    for extra in extra_src:
        extra_root = Path(extra).resolve()
        if not extra_root.is_dir():
            raise SystemExit(f"check_deps: product source directory not found: {extra_root}")
        components.extend(discover_components(extra_root, root))
    declared = resolve_dependencies(components)
    include_edges: Dict[str, Dict[str, IncludeSite]] = {}
    for source, target, site in scan_includes(components, root):
        include_edges.setdefault(source, {}).setdefault(target, site)

    analysis = Analysis(
        root=root,
        components=components,
        declared=declared,
        include_edges=include_edges,
    )

    graph = analysis.dependencies

    for cycle in find_cycles(graph):
        analysis.violations.append(
            Violation(
                kind="cycle",
                source=cycle[0],
                target=cycle[-1],
                message=" -> ".join(cycle + [cycle[0]]),
            )
        )

    for source in sorted(include_edges):
        for target in sorted(include_edges[source]):
            if target in declared.get(source, set()):
                continue
            site = include_edges[source][target]
            analysis.violations.append(
                Violation(
                    kind="include",
                    source=source,
                    target=target,
                    message=(
                        f"{source} -> {target}: {site.path}:{site.line} includes "
                        f"'{site.directive}' but {target} is not declared in "
                        f"REQUIRES/PRIV_REQUIRES"
                    ),
                )
            )

    for component in components:
        if matrix.layer_of(component.name) is None:
            analysis.warnings.append(
                f"{component.name}: no layer assigned in {_display(layers_path, root)}"
            )

    for source in sorted(graph):
        source_layer = matrix.layer_of(source)
        if source_layer is None:
            continue
        if not matrix.is_layer(source_layer):
            analysis.warnings.append(
                f"{source}: unknown layer '{source_layer}' in {_display(layers_path, root)}"
            )
            continue
        for target in sorted(graph[source]):
            target_layer = matrix.layer_of(target)
            if target_layer is None:
                continue
            if target_layer == source_layer:
                continue
            if target_layer in matrix.allowed.get(source_layer, set()):
                continue
            analysis.violations.append(
                Violation(
                    kind="layer",
                    source=source,
                    target=target,
                    message=(
                        f"{source} -> {target}: layer '{source_layer}' may not depend "
                        f"on layer '{target_layer}'"
                    ),
                )
            )

    analysis.violations.sort(key=Violation.sort_key)
    analysis.warnings.sort()
    return analysis


def _display(path: Path, root: Path) -> str:
    try:
        return str(path.resolve().relative_to(root))
    except ValueError:
        return str(path)


# ---------------------------------------------------------------------------
# Reporting
# ---------------------------------------------------------------------------


def format_report(analysis: Analysis, strict: bool) -> str:
    components = analysis.components
    graph = analysis.dependencies
    edges = sum(len(targets) for targets in graph.values())

    lines: List[str] = []
    lines.append("hq_platform dependency check")
    lines.append(f"root: {analysis.root}")
    lines.append(
        "components: "
        + ", ".join(sorted(component.name for component in components))
    )
    lines.append(f"dependency edges: {edges}")
    lines.append("")

    cycles = [v for v in analysis.violations if v.kind == "cycle"]
    includes = [v for v in analysis.violations if v.kind == "include"]
    layers = [v for v in analysis.violations if v.kind == "layer"]

    lines.append(f"Cycles ({len(cycles)}):")
    lines.extend(f"  - {violation.message}" for violation in cycles)
    if not cycles:
        lines.append("  none")
    lines.append("")

    lines.append(f"Undeclared includes ({len(includes)}):")
    lines.extend(f"  - {violation.message}" for violation in includes)
    if not includes:
        lines.append("  none")
    lines.append("")

    lines.append(f"Layer violations ({len(layers)}):")
    lines.extend(f"  - {violation.message}" for violation in layers)
    if not layers:
        lines.append("  none")
    lines.append("")

    lines.append(f"Warnings ({len(analysis.warnings)}):")
    lines.extend(f"  - {warning}" for warning in analysis.warnings)
    if not analysis.warnings:
        lines.append("  none")
    lines.append("")

    total = len(analysis.violations)
    if strict:
        verdict = (
            f"Strict mode: {total} violation(s) found."
            if total
            else "Strict mode: no violations."
        )
    else:
        verdict = (
            f"Report mode: {total} violation(s) found (exit 0; "
            "use --strict to fail)."
            if total
            else "Report mode: no violations found."
        )
    lines.append(verdict)
    return "\n".join(lines)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="check_deps.py",
        description=(
            "Check the hq_platform component dependency architecture "
            "(cycles, undeclared includes, layer matrix)."
        ),
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--report",
        dest="mode",
        action="store_const",
        const="report",
        help="print the violations and always exit 0 (default)",
    )
    mode.add_argument(
        "--strict",
        dest="mode",
        action="store_const",
        const="strict",
        help="print the violations and exit 1 when any violation is found",
    )
    parser.set_defaults(mode="report")
    parser.add_argument(
        "--root",
        type=Path,
        default=REPO_ROOT,
        help="repository root (default: parent of the tools/ directory)",
    )
    parser.add_argument(
        "--src",
        default="src",
        help="source directory, relative to --root (default: src)",
    )
    parser.add_argument(
        "--layers",
        type=Path,
        default=None,
        help="layer matrix file (default: <root>/tools/layers.yml)",
    )
    parser.add_argument(
        "--extra-src",
        type=Path,
        action="append",
        default=[],
        help="product source directory analysed together with the platform "
        "(repeatable; may lie outside --root)",
    )
    parser.add_argument(
        "--extra-layers",
        type=Path,
        default=None,
        help="product layer file merged into the platform matrix",
    )
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        analysis = analyze(
            root=args.root,
            src=args.src,
            layers=args.layers,
            extra_src=args.extra_src,
            extra_layers=args.extra_layers,
        )
    except LayerFileError as error:
        print(f"check_deps: {error}", file=sys.stderr)
        return 2

    strict = args.mode == "strict"
    print(format_report(analysis, strict))
    if strict and analysis.has_violations:
        return 1
    return 0


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
