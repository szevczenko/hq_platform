"""pytest configuration for the repository tooling tests.

The tools live in ``tools/`` and are plain modules (no package), so the
directory is put on ``sys.path`` to let the tests import them directly.
"""

from __future__ import annotations

import os
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
CODEGEN_DIR = TOOLS_DIR / "codegen"

# kconfiglib resolves `source` lines relative to $srctree, which defaults to
# the process working directory. The tooling tests run from the CMake build
# directory, so point $srctree at the repository root to resolve the Kconfig
# tree exactly as the CMake configure step does.
os.environ.setdefault("srctree", str(REPO_ROOT))

# tools/ holds the standalone tool modules (check_deps.py); tools/codegen holds
# the contract generator modules (contract.py, asyncapi.py, cheader.py,
# generate.py, validate.py). Both directories are plain module directories, not
# packages, so they are put on sys.path to let the tests import them directly -
# the same way `python tools/codegen/generate.py` imports them.
for _tool_dir in (TOOLS_DIR, CODEGEN_DIR):
    if str(_tool_dir) not in sys.path:
        sys.path.insert(0, str(_tool_dir))
