"""battery.py's checks over boot 2's dasd and powerd lines (22-23 Nov, iOS 27)."""

import unittest

from tools.devicerun.battery import BATTERY
from tools.devicerun.rules import FAIL, PASS
from tools.devicerun.test_support import make_record, run_rows

UNMATCHED = 'No match for AppleSmartBatteryPack IOService'
NOT_FOUND = 'Failed to find battery pack with ID 0'
SCORED = 'com.apple.healthd.sync.cloud.periodic:55C469:['


def record(message: str, process: str, second: int = 0) -> dict:
    return make_record(
        message,
        process=process,
        second=second,
        boot='B2',
        subsystem='com.apple.duetactivityscheduler',
        date='2026-11-23 00:14',
        tz='+0000',
    )


DASD = '/usr/libexec/dasd'
POWERD = '/System/Library/CoreServices/powerd.bundle/powerd'


def results(*records: dict) -> dict:
    return run_rows(BATTERY, *records)


class Battery(unittest.TestCase):
    def test_boot_2_had_no_pack(self):
        got = results(record(UNMATCHED, DASD), record(UNMATCHED, DASD, 1), record(NOT_FOUND, POWERD, 2))
        self.assertEqual(got['battery.pack-unmatched'].verdict, FAIL)
        self.assertEqual(got['battery.pack-not-found'].verdict, FAIL)

    def test_a_published_pack_passes(self):
        got = results(record(SCORED, DASD))
        self.assertEqual(got['battery.pack-unmatched'].verdict, PASS)
        self.assertEqual(got['battery.pack-not-found'].verdict, PASS)


if __name__ == '__main__':
    unittest.main()
