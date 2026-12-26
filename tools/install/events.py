"""The device's file-event history, kept valid across the Mac's mounts of its volumes.

iPadOS's fseventsd keeps a log per volume: in the volume's .fseventsd, and for the read-only root in db/fseventsd on
Data. At boot it throws a log away (24B119 fseventsd, the "out of sync with volume" check) when the last-modified
time of the volume the log is on (HFSIOC_GET_LAST_MTIME, which APFS answers) is more than SYNC_WINDOW seconds past
the change time of the log's fseventsd-uuid file: somebody changed the volume without logging. Every watcher then
starts over (the file indexer lists every root again). One file written from the Mac moves the volume's time, so a
deploy did that to the boot after it.

kept() reads that verdict as the device left the volume, before a tool writes. stamp() gives the uuid files a new
change time after the tool's last write, which is what fseventsd does itself when it unmounts a volume. A tool stamps
only a history that was still valid when it began, and only for writes of its own that no watcher on the device needs
an event for (the boot files and staged trees under Switch/, read by path at boot).

macOS's own fseventsd adds log files of its own, named by the Mac's event counter, when it unmounts a volume macOS
mounted by itself in /Volumes; it adds none to a nobrowse mount. silence() and restore() take such a mount over:
fseventsd writes nothing where it finds no_log.
"""

import contextlib
import ctypes
import os
from pathlib import Path

DIRECTORY = '.fseventsd'
NO_LOG = 'no_log'
UUID_FILES = (Path(DIRECTORY) / 'fseventsd-uuid', Path('db/fseventsd/fseventsd-uuid'))
SYNC_WINDOW = 119
GET_LAST_MTIME = 0x40046813  # HFSIOC_GET_LAST_MTIME: _IOR('h', 19, uint32_t)


def last_modified(root: str | Path) -> int | None:
    """Return the volume's last-modified time in seconds, or None on a file system that has none (the FAT)."""
    value = ctypes.c_uint32(0)
    fsctl = getattr(ctypes.CDLL(None, use_errno=True), 'fsctl', None)
    if fsctl is None or fsctl(os.fsencode(root), ctypes.c_ulong(GET_LAST_MTIME), ctypes.byref(value), 0):
        return None
    return value.value


def kept(root: str | Path) -> list[Path]:
    """Return the uuid files, relative to `root`, of the histories the device would keep as the volume is now."""
    modified = last_modified(root)
    valid = []
    for relative in UUID_FILES if modified is not None else ():
        with contextlib.suppress(OSError):
            if modified - int((Path(root) / relative).stat().st_ctime) <= SYNC_WINDOW:
                valid.append(relative)
    return valid


def stamp(root: str | Path, valid: list[Path]) -> None:
    """Mark the histories kept() found valid as current with the volume, after the last write to it."""
    for relative in valid:
        with contextlib.suppress(OSError):
            os.utime(Path(root) / relative)


def silence(root: str | Path) -> list[Path]:
    """Tell macOS's fseventsd to add nothing when it unmounts `root`; return what was added, relative to the root."""
    directory = Path(root) / DIRECTORY
    added = []
    try:
        if not directory.is_dir():
            directory.mkdir()
            added.append(Path(DIRECTORY))
        marker = directory / NO_LOG
        if not marker.exists():
            marker.touch()
            added.insert(0, Path(DIRECTORY) / NO_LOG)
    except OSError:
        pass
    return added


def restore(root: str | Path, added: list[Path]) -> None:
    """Remove exactly what silence() added, the marker before a directory that held nothing else."""
    for relative in added:
        path = Path(root) / relative
        with contextlib.suppress(OSError):
            path.rmdir() if path.is_dir() else path.unlink()
