"""
File helpers.
"""

import os
import threading
from pathlib import Path


def write_atomic(path: Path, data: bytes | str) -> None:
    """Write a file so readers see the old contents or the new, never a
    partial file (e.g. after a crash or a full disk mid-write)."""
    if isinstance(data, str):
        data = data.encode()
    # Unique per writer, so concurrent writes of one file can't mix
    tmp = path.with_name(f".{path.name}.{os.getpid()}.{threading.get_ident()}.tmp")
    try:
        tmp.write_bytes(data)
        os.replace(tmp, path)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise
