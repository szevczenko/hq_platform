"""Product extension point (ARCH-32).

A product outside this repository adds a Kconfig fragment (HQ_PRODUCT_DIR),
registers its own components, and runs check_deps over platform plus product.
Every test builds the product in ``tmp_path``; nothing under the repository is
edited.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

import check_deps
import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
POSIX_DEFCONFIG = REPO_ROOT / "defconfig" / "posix.defconfig"


def make_product(directory: Path) -> Path:
    component = directory / "components" / "prod_widget"
    (component / "include").mkdir(parents=True)
    (directory / "Kconfig").write_text(
        'config PRODUCT_WIDGET\n  bool "Product widget"\n  default y\n  depends on HQ_OSAL\n',
        encoding="utf-8",
    )
    (directory / "CMakeLists.txt").write_text(
        "hq_register_component(prod_widget\n"
        "  DIR ${CMAKE_CURRENT_LIST_DIR}/components/prod_widget\n"
        "  SYMBOL PRODUCT_WIDGET)\n",
        encoding="utf-8",
    )
    (component / "CMakeLists.txt").write_text(
        "add_library(prod_widget STATIC widget.c)\n"
        "target_include_directories(prod_widget PUBLIC include)\n"
        "target_link_libraries(prod_widget PUBLIC hq_osal)\n",
        encoding="utf-8",
    )
    (component / "include" / "widget.h").write_text("int widget_answer(void);\n", encoding="utf-8")
    (component / "widget.c").write_text(
        '#include "widget.h"\n#include "hq_config.h"\n'
        '#ifndef CONFIG_PRODUCT_WIDGET\n#error "product symbol missing"\n#endif\n'
        "int widget_answer(void) { return 42; }\n",
        encoding="utf-8",
    )
    defconfig = directory / "product.defconfig"
    defconfig.write_text(
        POSIX_DEFCONFIG.read_text(encoding="utf-8") + "CONFIG_PRODUCT_WIDGET=y\n",
        encoding="utf-8",
    )
    return directory


def test_product_symbol_is_validated_through_the_environment(tmp_path):
    product = make_product(tmp_path / "product")
    env = {**os.environ, "HQ_PRODUCT_DIR": str(product)}
    result = subprocess.run(
        [sys.executable, str(REPO_ROOT / "scripts" / "validate_config.py"),
         str(REPO_ROOT / "Kconfig"), str(product / "product.defconfig")],
        capture_output=True, text=True, env=env, cwd=REPO_ROOT, check=False,
    )
    assert result.returncode == 0, result.stderr


def test_platform_kconfig_loads_without_a_product(tmp_path):
    env = {k: v for k, v in os.environ.items() if k != "HQ_PRODUCT_DIR"}
    result = subprocess.run(
        [sys.executable, str(REPO_ROOT / "scripts" / "validate_config.py"),
         str(REPO_ROOT / "Kconfig"), str(POSIX_DEFCONFIG)],
        capture_output=True, text=True, env=env, cwd=REPO_ROOT, check=False,
    )
    assert result.returncode == 0, result.stderr


@pytest.mark.skipif(shutil.which("cmake") is None or shutil.which("cc") is None,
                    reason="cmake and a C compiler are required")
def test_product_component_builds_without_editing_the_platform(tmp_path):
    product = make_product(tmp_path / "product")
    build = tmp_path / "build"
    env = {k: v for k, v in os.environ.items() if k != "IDF_PATH"}
    configure = subprocess.run(
        ["cmake", "-S", str(REPO_ROOT), "-B", str(build),
         f"-DHQ_DEFCONFIG={product / 'product.defconfig'}",
         f"-DHQ_PRODUCT_DIR={product}"],
        capture_output=True, text=True, env=env, check=False,
    )
    assert configure.returncode == 0, configure.stdout + configure.stderr
    built = subprocess.run(
        ["cmake", "--build", str(build), "--target", "prod_widget"],
        capture_output=True, text=True, env=env, check=False,
    )
    assert built.returncode == 0, built.stdout + built.stderr
    assert "CONFIG_PRODUCT_WIDGET" in (build / "hq_config.h").read_text(encoding="utf-8")


def write_component(root: Path, name: str, deps: str = "", include: str = "") -> None:
    directory = root / name
    directory.mkdir(parents=True)
    (directory / "CMakeLists.txt").write_text(
        f'idf_component_register(SRCS "{name}.c" INCLUDE_DIRS "include" REQUIRES {deps})\n',
        encoding="utf-8",
    )
    (directory / "include").mkdir()
    (directory / "include" / f"{name}.h").write_text("\n", encoding="utf-8")
    (directory / f"{name}.c").write_text(include + "\n", encoding="utf-8")


def make_platform(root: Path) -> Path:
    src = root / "src"
    write_component(src, "plat_a")
    write_component(src, "plat_b", deps="plat_a")
    (root / "tools").mkdir()
    layers = root / "tools" / "layers.yml"
    layers.write_text(
        "version: 1\nlayers:\n  core: {allowed: []}\ncomponents:\n  plat_a: core\n  plat_b: core\n",
        encoding="utf-8",
    )
    return layers


def test_check_deps_covers_platform_and_product(tmp_path):
    platform = tmp_path / "platform"
    layers = make_platform(platform)
    product_src = tmp_path / "product" / "src"
    write_component(product_src, "prod_c", deps="plat_a")
    product_layers = tmp_path / "product" / "layers.yml"
    product_layers.write_text(
        "version: 1\nlayers:\n  product: {allowed: [core]}\ncomponents:\n  prod_c: product\n",
        encoding="utf-8",
    )
    analysis = check_deps.analyze(platform, layers=layers, extra_src=[product_src],
                                  extra_layers=product_layers)
    assert not analysis.has_violations
    assert "prod_c" in {c.name for c in analysis.components}


def test_platform_may_not_depend_on_the_product(tmp_path):
    platform = tmp_path / "platform"
    layers = make_platform(platform)
    write_component(platform / "src", "plat_c", deps="prod_c")
    product_src = tmp_path / "product" / "src"
    write_component(product_src, "prod_c")
    product_layers = tmp_path / "product" / "layers.yml"
    product_layers.write_text(
        "version: 1\nlayers:\n  product: {allowed: [core]}\ncomponents:\n  prod_c: product\n",
        encoding="utf-8",
    )
    (platform / "tools" / "layers.yml").write_text(
        "version: 1\nlayers:\n  core: {allowed: []}\ncomponents:\n  plat_a: core\n  plat_b: core\n  plat_c: core\n",
        encoding="utf-8",
    )
    analysis = check_deps.analyze(platform, layers=layers, extra_src=[product_src],
                                  extra_layers=product_layers)
    assert any(v.kind == "layer" and v.source == "plat_c" for v in analysis.violations)


def test_product_layers_cannot_redefine_the_platform(tmp_path):
    platform = tmp_path / "platform"
    layers = make_platform(platform)
    product_layers = tmp_path / "layers.yml"
    product_layers.write_text("version: 1\nlayers:\n  core: {allowed: [core]}\n", encoding="utf-8")
    with pytest.raises(check_deps.LayerFileError):
        check_deps.analyze(platform, layers=layers, extra_layers=product_layers)
