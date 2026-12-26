"""Shared synthetic log record helpers for devicerun unit tests."""

from tools.devicerun import devicerun

KERNEL = '/System/Library/Kernels/kernel.development'


def make_record(  # noqa: PLR0913
    message: str,
    *,
    process: str = KERNEL,
    second: float = 0,
    boot: str = 'BOOT0001',
    subsystem: str = '',
    category: str = '',
    level: str = 'Default',
    date: str = '2026-11-08 12:00',
    tz: str = '-0800',
    pid: int | None = None,
) -> dict:
    whole = int(second)
    micro = round((second - whole) * 1_000_000)
    rec = {
        'timestamp': f'{date}:{whole:02d}.{micro:06d}{tz}',
        'bootUUID': boot,
        'processImagePath': process,
        'subsystem': subsystem,
        'category': category,
        'messageType': level,
        'eventMessage': message,
    }
    if pid is not None:
        rec['processID'] = pid
    return rec


def run_rows(checks: list, *records: dict) -> dict:
    found, _ = devicerun.run_checks(list(records), checks)
    return {r.check.name: r for r in found}
