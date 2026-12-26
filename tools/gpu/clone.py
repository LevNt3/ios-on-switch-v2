"""APFS copy-on-write clone helper with shutil.copyfile fallback."""

import ctypes
import os
import shutil
from pathlib import Path

_LIBC = ctypes.CDLL(None, use_errno=True)


def clone_file(source: Path | str, target: Path | str) -> None:
    """Clone `source` to `target` via APFS clonefile, falling back to byte copy."""
    src = Path(source)
    dst = Path(target)
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    if _LIBC.clonefile(os.fsencode(os.path.realpath(src)), os.fsencode(dst), 0):
        shutil.copyfile(src, dst)
