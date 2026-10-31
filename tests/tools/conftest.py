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

# kconfiglib resolves `source` lines relative to $srctree, which defaults to
# the process working directory. The tooling tests run from the CMake build
# directory, so point $srctree at the repository root to resolve the Kconfig
# tree exactly as the CMake configure step does.
os.environ.setdefault("srctree", str(REPO_ROOT))

if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
