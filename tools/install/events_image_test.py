"""events.py on a real APFS volume: a scratch image mounted the ways the tools and macOS mount the card's volumes.

macOS only (hdiutil, diskutil, its fseventsd), so local and manual:
`python3 -m unittest tools.install.events_image_test` from the repository root.
"""

import gzip
import os
import plistlib
import re
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

from tools.install import card as cards, events, host


def run(*command: str) -> bytes:
    return subprocess.run(command, capture_output=True, check=True).stdout


class ImageTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.log = host.Log(Path(self.tmp.name) / 'log.txt')
        self.addCleanup(self.log.file.close)
        image = Path(self.tmp.name) / 'data.dmg'
        run('hdiutil', 'create', '-size', '24m', '-fs', 'APFS', '-volname', 'SwitchEventsTest', str(image))
        attached = plistlib.loads(run('hdiutil', 'attach', '-nomount', '-plist', str(image)))
        wholes = [e['dev-entry'] for e in attached['system-entities'] if re.fullmatch(r'/dev/disk\d+', e['dev-entry'])]
        self.whole = min(wholes, key=lambda entry: int(entry[len('/dev/disk') :]))
        self.addCleanup(subprocess.run, ['hdiutil', 'detach', '-force', self.whole], capture_output=True, check=False)
        store = self.whole.rsplit('/', 1)[-1]
        deadline = time.monotonic() + 20
        self.volume = None
        while self.volume is None and time.monotonic() < deadline:
            for container in plistlib.loads(run('diskutil', 'apfs', 'list', '-plist'))['Containers']:
                if any(s['DeviceIdentifier'].startswith(store) for s in container['PhysicalStores']):
                    self.volume = container['Volumes'][0]['DeviceIdentifier']
        self.assertIsNotNone(self.volume)
        with cards.mounted(self.volume, self.log) as root:
            directory = root / events.DIRECTORY
            directory.mkdir(exist_ok=True)
            for stale in directory.iterdir():
                stale.unlink()
            (directory / 'fseventsd-uuid').write_text('6F1D0B3C-0000-0000-0000-000000001234')
            with gzip.open(directory / '00000000001a2b3c', 'wb') as log:
                log.write(b'3SLD' + os.urandom(600))
            (root / 'Switch').mkdir()
        cards._histories.clear()

    def verdict(self) -> list[str]:
        with cards.mounted(self.volume, self.log, read_only=True) as root:
            return [str(p) for p in events.kept(root)]

    def age(self) -> None:
        """Put the uuid file's change time out of reach of the volume's next modification, as on a card moved over."""
        time.sleep(events.SYNC_WINDOW + 3)

    def test_reading_changes_nothing_and_a_write_of_ours_keeps_the_history(self):
        self.assertEqual(self.verdict(), ['.fseventsd/fseventsd-uuid'])
        self.age()
        self.assertEqual(self.verdict(), ['.fseventsd/fseventsd-uuid'])
        cards._histories.clear()
        with cards.mounted(self.volume, self.log) as root:
            (root / 'Switch/deployed.json').write_text('{}')
        self.assertEqual(self.verdict(), ['.fseventsd/fseventsd-uuid'])

    def test_a_write_without_the_stamp_is_what_drops_it(self):
        self.age()
        with tempfile.TemporaryDirectory() as directory:
            run(
                'diskutil', 'mount', '-mountOptions', 'nobrowse,noatime,noowners', '-mountPoint', directory, self.volume
            )
            (Path(directory) / 'Switch/deployed.json').write_text('{}')
            run('diskutil', 'unmount', self.volume)
        self.assertEqual(self.verdict(), [])

    def names(self) -> list[str]:
        with cards.mounted(self.volume, self.log, read_only=True) as root:
            return sorted(p.name for p in (root / events.DIRECTORY).iterdir())

    def test_our_mount_and_a_write_add_nothing_to_the_log(self):
        names = self.names()
        with cards.mounted(self.volume, self.log) as root:
            (root / 'Switch/deployed.json').write_text('{}')
            time.sleep(5)
        self.assertEqual(self.names(), names)

    def test_macos_own_mount_is_taken_back_without_its_log(self):
        names = self.names()
        run('diskutil', 'mount', self.volume)
        time.sleep(5)
        self.assertEqual(self.names(), names)

    def test_macos_own_mount_left_alone_adds_its_log(self):
        names = self.names()
        run('diskutil', 'mount', self.volume)
        time.sleep(5)
        run('diskutil', 'unmount', self.volume)
        self.assertGreater(len(self.names()), len(names))


if __name__ == '__main__':
    unittest.main()
