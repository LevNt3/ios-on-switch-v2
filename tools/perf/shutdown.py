"""Shut the running Switch down over USB and wait until it has left the bus.

A held POWER button cuts the power under iPadOS: nothing is unmounted, the last minutes of log never reach the card,
and the next boot starts from a volume in that state. The diagnostics relay's Shutdown request (what
`idevicediagnostics shutdown` sends through lockdown) has the device run its own shutdown instead: every process
ended, every volume unmounted, then the PMIC off. The request takes effect once its sender disconnects, so the wait
is a log stream opened first that ends when the device leaves USB. Our drivers turn the panel off and take the port
off the bus in the last step, after the unmounts (switch_shutdown_devices), but Apple's USB stack may detach sooner,
so the dark panel is the signal that the card can come out, not the detach.
"""

from __future__ import annotations

import shutil
import subprocess
import sys

# A debug kernel panics a shutdown still running after 25 s and its watchdog resets the SoC at 45 s
# (kernel/switch/shutdown/shutdown.c), so a device still on the bus after this is not shutting down.
WAIT_S = 60
NEVER_LOGGED = 'com.brunostjohn.switch.shutdown-wait'


def commands(udid: str | None) -> tuple[list[str], list[str]]:
    """Return the stream that ends when the device leaves USB, and the request."""
    device = ['-u', udid] if udid else []
    return (
        ['idevicesyslog', *device, '--exit', '--match', NEVER_LOGGED],
        ['idevicediagnostics', *device, 'shutdown'],
    )


def shut_down(udid: str | None, wait_s: int = WAIT_S) -> int:
    """Ask for the shutdown and wait for the device to go; 0 once it has left USB."""
    watch, ask = commands(udid)
    for cmd in (watch, ask):
        if not shutil.which(cmd[0]):
            raise SystemExit(f'{cmd[0]} is not installed (brew install libimobiledevice)')
    with subprocess.Popen(watch, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as gone:
        asked = subprocess.run(ask, capture_output=True, text=True, check=False)
        if asked.returncode:
            gone.kill()
            print(f'shutdown not asked: {(asked.stderr or asked.stdout).strip()}', file=sys.stderr)
            return asked.returncode
        try:
            gone.wait(timeout=wait_s)
        except subprocess.TimeoutExpired:
            gone.kill()
            print(
                f'the Switch is still on USB {wait_s} s after the shutdown request: do not pull the card. Its next '
                "boot's `SwitchPowerTrail: durable mark` line names the step the shutdown stopped after.",
                file=sys.stderr,
            )
            return 1
    print('the Switch has left USB and is shutting down: pull the card once the panel is dark', file=sys.stderr)
    return 0


HINT = (
    'before the card comes out: `bazel run //tools/perf -- shutdown` (or pull with --shutdown), never a held POWER '
    'button'
)
