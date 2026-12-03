# SPDX-License-Identifier: GPL-3.0-or-later
"""Load the immutable GC/Wii maintainer-tool provider pinned by this engine."""
from pathlib import Path
import os
import sys

ROOT = Path(os.environ.get('WIILLR_CORE_SOURCE_DIR',Path(__file__).resolve().parents[1]/'external/gc-wii-core'))/'tools'
if not (ROOT / "debug_transport.py").is_file() or not (ROOT / "artifact_closure.py").is_file():
    raise RuntimeError("Initialize the pinned external/gc-wii-core submodule")
sys.path.insert(0, str(ROOT))
