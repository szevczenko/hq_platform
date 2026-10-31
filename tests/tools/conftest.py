"""pytest configuration for the repository tooling tests.

The tools live in ``tools/`` and are plain modules (no package), so the
directory is put on ``sys.path`` to let the tests import them directly.
"""

from __future__ import annotations

import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"

if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
