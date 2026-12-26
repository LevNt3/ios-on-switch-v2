"""Shared quiet file logging wrapper for Bazel install/pretranslate actions."""

import sys
import tempfile
from collections.abc import Callable
from pathlib import Path

from tools.install import host, progress

TAIL_LINES = 40


class FileLog(host.Log):
    """Everything to the file only: Bazel shows an action's output, and a successful one has nothing to say."""

    def __call__(self, *parts: object) -> None:
        self.quiet(*parts)


def run_logged(action: Callable[[host.Log], None]) -> int:
    with tempfile.NamedTemporaryFile('w', prefix='switch-translate-', suffix='.log', delete=False) as f:
        log_path = Path(f.name)
    log = FileLog(log_path)
    progress.SCREEN = progress.Screen(out=log.file, tty=False)
    try:
        action(log)
    except (host.HostError, OSError) as error:
        log('FAILED:', error)
        sys.stderr.write(''.join(log_path.read_text().splitlines(keepends=True)[-TAIL_LINES:]))
        return 1
    finally:
        log.file.close()
    log_path.unlink()
    return 0
