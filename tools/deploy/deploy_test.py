"""Boot-entry and overlay sync, and the log pull, on plain directories (no card)."""

import argparse
import base64
import contextlib
import hashlib
import io
import json
import os
import plistlib
import struct
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.deploy import deploy, deployed, joycon_pairing, poster_snapshots, pull_logs, ssh_keys, system_apps
from tools.install import bootstrap, bootstrap_migration, card as cards, host, renamed
from tools.trustcache.trustcache import trust_module

Log = host.MemoryLog


def package(root: Path, generation: int = 0):
    root = Path(root)
    for name in ('bl31.bin', 'bl33.bin'):
        path = root / 'switchroot/ios' / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(name.encode() * (10 + (generation if name == 'bl33.bin' else 0)))
    (root / 'bootloader/ini').mkdir(parents=True, exist_ok=True)
    (root / 'bootloader/ini/ios.ini').write_text('[iOS]\nl4t=1\n')
    overlay = root / 'overlay/usr/sbin/BlueTool'
    overlay.parent.mkdir(parents=True, exist_ok=True)
    overlay.write_bytes(b'tool %d' % generation)
    overlay.chmod(0o555)


class SyncTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.home = os.environ.get('SWITCH_HOME')
        os.environ['SWITCH_HOME'] = str(self.root / 'state')
        package(self.root / 'pkg0')
        package(self.root / 'pkg1', generation=1)
        self.fat = self.root / 'fat'
        for relative in (
            'bootloader/hekate_ipl.ini',
            'switchroot/ubuntu/boot.scr',
            'switchroot/ios/old.bin',
            'switchroot/ios/._old.bin',
            'switchroot/ios/boot.scr',
            'switchroot/ios/bootargs.txt',
            'switchroot/ios/IOS17.SII.001',
            'switchroot/ios/IOS27.SII.005',
            'switchroot/ios/install/21H461/part-00.bin',
            'switchroot/ios/install/24B119/bl33.bin',
            'payload.bin',
        ):
            (self.fat / relative).parent.mkdir(parents=True, exist_ok=True)
            (self.fat / relative).write_bytes(b'x')

    def tearDown(self):
        if self.home is None:
            os.environ.pop('SWITCH_HOME', None)
        else:
            os.environ['SWITCH_HOME'] = self.home
        self.tmp.cleanup()

    def snapshot(self):
        return {p.relative_to(self.fat).as_posix(): p.read_bytes() for p in self.fat.rglob('*') if p.is_file()}

    def test_boot_entry_only_touches_our_files_and_is_idempotent(self):
        log = Log()
        changed, removed = cards.sync_boot_entry(self.fat, self.root / 'pkg0', log)
        self.assertEqual(len(changed), 3)
        self.assertEqual(removed, ['switchroot/ios/boot.scr', 'switchroot/ios/old.bin'])
        files = self.snapshot()
        for untouched in (
            'bootloader/hekate_ipl.ini',
            'switchroot/ubuntu/boot.scr',
            'switchroot/ios/bootargs.txt',
            'switchroot/ios/IOS17.SII.001',
            'switchroot/ios/IOS27.SII.005',
            'switchroot/ios/install/21H461/part-00.bin',
            'switchroot/ios/install/24B119/bl33.bin',
            'payload.bin',
        ):
            self.assertEqual(files[untouched], b'x')
        self.assertNotIn('switchroot/ios/._old.bin', files)
        self.assertEqual(files[cards.NEVER_INDEX], b'')
        self.assertEqual(cards.sync_boot_entry(self.fat, self.root / 'pkg0', log), ([], []))
        changed, _ = cards.sync_boot_entry(self.fat, self.root / 'pkg1', log)
        self.assertEqual(changed, ['switchroot/ios/bl33.bin'])

    def test_the_never_index_mark_is_added_once_and_never_rewritten(self):
        cards.sync_boot_entry(self.fat, self.root / 'pkg0', Log(), dry_run=True)
        self.assertFalse((self.fat / cards.NEVER_INDEX).exists())
        (self.fat / cards.NEVER_INDEX).write_bytes(b'the owner made this one')
        cards.sync_boot_entry(self.fat, self.root / 'pkg0', Log())
        self.assertEqual((self.fat / cards.NEVER_INDEX).read_bytes(), b'the owner made this one')
        self.assertFalse(cards.mark_never_indexed(self.fat))
        (self.fat / cards.NEVER_INDEX).unlink()
        self.assertTrue(cards.mark_never_indexed(self.fat))
        self.assertEqual((self.fat / cards.NEVER_INDEX).read_bytes(), b'')

    def test_the_icons_former_name_goes_and_other_icons_stay(self):
        for relative in ('bootloader/res/icon_ios.bmp', 'bootloader/res/icon_android_hue.bmp'):
            (self.fat / relative).parent.mkdir(parents=True, exist_ok=True)
            (self.fat / relative).write_bytes(b'x')
        _, removed = cards.sync_boot_entry(self.fat, self.root / 'pkg0', Log())
        self.assertIn('bootloader/res/icon_ios.bmp', removed)
        files = self.snapshot()
        self.assertNotIn('bootloader/res/icon_ios.bmp', files)
        self.assertEqual(files['bootloader/res/icon_android_hue.bmp'], b'x')

    def test_a_copy_of_the_entry_under_another_name_is_replaced_in_place(self):
        old = (
            '[Old]\nl4t=1\nboot_prefixes=/switchroot/old-entry/\nid=OLD\nbootwait=0\n'
            'scan_dev_for_extlinux=setexpr.l ios_uboot *0x60005010\nbootcmd_mmc0=true\n'
        )
        for relative, data in (
            ('bootloader/ini/old-entry.ini', old),
            ('bootloader/ini/._old-entry.ini', 'x'),
            ('bootloader/ini/ubuntu.ini', '[L4T]\nl4t=1\nboot_prefixes=/switchroot/ubuntu/\n'),
            ('switchroot/old-entry/loader.uboot.bin', 'x'),
            ('switchroot/old-entry/._loader.uboot.bin', 'x'),
            ('switchroot/._old-entry', 'x'),
            ('bootloader/ini/older.ini', '[Older]\nl4t=1\nboot_prefixes=/switchroot/older/\n'),
            ('switchroot/older/loader.uboot.bin', 'x'),
        ):
            (self.fat / relative).parent.mkdir(parents=True, exist_ok=True)
            (self.fat / relative).write_text(data)
        _, removed = cards.sync_boot_entry(self.fat, self.root / 'pkg0', Log(), dry_run=True)
        self.assertIn('bootloader/ini/old-entry.ini', removed)
        self.assertTrue((self.fat / 'bootloader/ini/old-entry.ini').is_file())
        cards.sync_boot_entry(self.fat, self.root / 'pkg0', Log())
        files = self.snapshot()
        self.assertFalse((self.fat / 'switchroot/old-entry').exists())
        self.assertFalse([f for f in files if 'old-entry' in f or 'older' in f])
        for untouched in (
            'bootloader/hekate_ipl.ini',
            'bootloader/ini/ubuntu.ini',
            'switchroot/ubuntu/boot.scr',
            'payload.bin',
        ):
            self.assertIn(untouched, files)
        self.assertEqual(files['bootloader/ini/ios.ini'], b'[iOS]\nl4t=1\n')

    def test_the_volumes_folders_under_former_names_move_once(self):
        data = self.root / 'data'
        for relative in (
            'old-name/overlay/usr/sbin/BlueTool',
            'old-name/awdl-enable',
            'db/keep',
            'mobile/Library/com.example.old.joycon-pairing.imported.plist',
        ):
            (data / relative).parent.mkdir(parents=True, exist_ok=True)
            (data / relative).write_bytes(b'x')
        self.assertEqual(renamed.data_folder(data), data / 'old-name')
        self.assertEqual(len(renamed.migrate_data(data, Log())), 2)
        self.assertTrue((data / 'Switch/awdl-enable').is_file())
        self.assertTrue((data / renamed.PAIRING_RECORD).is_file())
        self.assertEqual(sorted(p.name for p in data.iterdir()), ['Switch', 'db', 'mobile'])
        self.assertEqual(renamed.data_folder(data), data / 'Switch')
        self.assertEqual(renamed.migrate_data(data, Log()), [])
        preboot = self.root / 'preboot'
        spec = {
            'cryptexes': [
                {'path': '/private/preboot/Switch-Staging/a.dmg'},
                {'path': '/private/preboot/Switch-Staging/b.dmg'},
            ]
        }
        for relative in ('Old-Staging/a.dmg', 'Old-Staging/b.dmg', 'Other/a.dmg'):
            (preboot / relative).parent.mkdir(parents=True, exist_ok=True)
            (preboot / relative).write_bytes(b'dmg')
        self.assertEqual(renamed.migrate_preboot(preboot, spec, Log(), dry_run=True), ['Old-Staging'])
        self.assertEqual(renamed.migrate_preboot(preboot, spec, Log()), ['Old-Staging'])
        self.assertEqual(sorted(p.name for p in preboot.iterdir()), ['Other', 'Switch-Staging'])

    def test_a_folder_the_user_cannot_read_is_not_a_former_name(self):
        data = self.root / 'data'
        (data / 'Switch/overlay').mkdir(parents=True)
        (data / 'audit').mkdir()
        (data / 'audit').chmod(0o000)
        try:
            self.assertEqual(renamed.data_folder(data), data / 'Switch')
            self.assertEqual(renamed.migrate_data(data, Log()), [])
        finally:
            (data / 'audit').chmod(0o755)

    def test_overlay_replaced_only_when_different(self):
        data = self.root / 'data'
        data.mkdir()
        log = Log()
        self.assertTrue(cards.sync_overlay(data, self.root / 'pkg0', log))
        self.assertTrue(os.access(data / 'Switch/overlay/usr/sbin/BlueTool', os.X_OK))
        self.assertFalse(cards.sync_overlay(data, self.root / 'pkg0', log))
        self.assertTrue(cards.sync_overlay(data, self.root / 'pkg1', log))

    def test_pull_logs_copies_what_exists(self):
        data = self.root / 'data'
        (data / 'db/diagnostics/Persist').mkdir(parents=True)
        (data / 'db/diagnostics/Persist/0000.tracev3').write_bytes(b'trace')
        (data / 'db/uuidtext/AB').mkdir(parents=True)
        (data / 'log/com.apple.xpc.launchd').mkdir(parents=True)
        (data / 'log/com.apple.xpc.launchd/launchd.log').write_text('launchd\n')
        (data / 'mobile').mkdir()
        out = pull_logs.pull(data, self.root / 'logs', Log())
        mirror = self.root / 'state/device-logs/mirror'
        self.assertEqual((mirror / 'diagnostics/Persist/0000.tracev3').read_bytes(), b'trace')
        self.assertEqual((out / 'launchd.log').read_text(), 'launchd\n')
        self.assertTrue((out / 'migration-state.txt').is_file())

    def test_log_mirror_copies_only_what_changed(self):
        card = self.root / 'card'
        (card / 'Persist').mkdir(parents=True)
        for name in ('0000.tracev3', '0001.tracev3', '0002.tracev3'):
            (card / 'Persist' / name).write_bytes(name.encode())
        mirror = self.root / 'mirror'
        self.assertEqual(pull_logs.mirror(card, mirror), (3, 36))
        self.assertEqual(pull_logs.mirror(card, mirror), (0, 0))
        (card / 'Persist/0002.tracev3').write_bytes(b'0002.tracev3 grew')
        (card / 'Persist/0000.tracev3').unlink()
        (card / 'Persist/0003.tracev3').write_bytes(b'new')
        held = mirror / 'Persist/0002.tracev3'
        linked = self.root / 'archive-0002.tracev3'
        os.link(held, linked)
        self.assertEqual(pull_logs.mirror(card, mirror), (2, 20))
        self.assertEqual(
            sorted(p.name for p in (mirror / 'Persist').iterdir()), ['0001.tracev3', '0002.tracev3', '0003.tracev3']
        )
        self.assertEqual(held.read_bytes(), b'0002.tracev3 grew')
        self.assertEqual(linked.read_bytes(), b'0002.tracev3', 'an archive linked to the old file keeps it')

    def test_pull_logs_copies_and_decodes_a_saved_panic(self):
        data = self.root / 'data'
        (data / 'Switch').mkdir(parents=True)
        (data / 'Switch/panic-2026-11-05-120000.log').write_text(
            'SwitchPanic record 1: ...\npanic: userspace watchdog timeout: no successful checkins from '
            'com.apple.backboardd (2 induced crashes) in 60 seconds\n'
        )
        (data / 'Switch/panic-2026-11-05-120000.kcdata').write_bytes(b'kcdata')
        # A stand-in for XNU's kcdata.py -s: the report a panic stackshot decodes to.
        report = {
            'binaryImages': [
                ['590d839a-82d2-30f1-a17d-0cc053420f73', 6442450944, 'S'],
                ['74f305ba-7e28-4e3f-6e7d-bd42b4ee7da1', 0, 'U'],
            ],
            'processByPid': {
                '53': {
                    'procname': 'backboardd',
                    'waitInfo': ['thread 900: semaphore port 0x1'],
                    'threadById': {
                        '900': {
                            'name': 'main',
                            'state': ['TH_WAIT', 'TH_UNINT'],
                            'kernelFrames': [[1, 16]],
                            'userFrames': [[0, 4096], [0, 8192]],
                        }
                    },
                },
                '27': {'procname': 'SpringBoard', 'threadById': {}},
            },
        }
        tool = self.root / 'kcdata.py'
        tool.write_text(f"import json, sys\nopen(sys.argv[2], 'w').write('{{}}\\n' + json.dumps({report!r}))\n")
        log = Log()
        out = pull_logs.pull(data, self.root / 'logs', log, pull_logs.Pull(kcdata=tool))
        self.assertEqual((out / 'panic-2026-11-05-120000.kcdata').read_bytes(), b'kcdata')
        self.assertTrue((out / 'panic-2026-11-05-120000.stackshot.ips').is_file())
        summary = (out / 'panic-2026-11-05-120000.threads.txt').read_text()
        self.assertIn('backboardd[53]: 1 threads', summary)
        self.assertIn('wait: thread 900: semaphore port 0x1', summary)
        self.assertIn('user: S:590d839a+0x1000 S:590d839a+0x2000', summary)
        self.assertIn('kernel: U:74f305ba+0x10', summary)
        self.assertNotIn('SpringBoard', summary)

    def test_pull_logs_copies_the_power_journal_and_wake_stackshots(self):
        data = self.root / 'data'
        (data / 'Switch').mkdir(parents=True)
        (data / 'Switch/power.log').write_text('SwitchPower journal\n12.345 SwitchBacklight: display off\n')
        (data / 'Switch/power.prev.log').write_text('SwitchPower journal\n')
        (data / 'Switch/wake-2026-11-05-120000.kcdata').write_bytes(b'kcdata')
        report = {
            'binaryImages': [['590d839a-82d2-30f1-a17d-0cc053420f73', 6442450944, 'S']],
            'processByPid': {
                '53': {
                    'procname': 'backboardd',
                    'threadById': {
                        '764': {
                            'name': 'com.apple.coreanimation.render-server',
                            'state': ['TH_WAIT', 'TH_UNINT'],
                            'userFrames': [[0, 4096]],
                        }
                    },
                },
                '27': {
                    'procname': 'SpringBoard',
                    'threadById': {'388': {'state': ['TH_WAIT'], 'userFrames': [[0, 8192]]}},
                },
                '99': {'procname': 'mediaserverd', 'threadById': {}},
            },
        }
        tool = self.root / 'kcdata.py'
        tool.write_text(f"import json, sys\nopen(sys.argv[2], 'w').write('{{}}\\n' + json.dumps({report!r}))\n")
        out = pull_logs.pull(data, self.root / 'logs', Log(), pull_logs.Pull(kcdata=tool))
        self.assertIn('display off', (out / 'power.log').read_text())
        self.assertTrue((out / 'power.prev.log').is_file())
        self.assertEqual((out / 'wake-2026-11-05-120000.kcdata').read_bytes(), b'kcdata')
        summary = (out / 'wake-2026-11-05-120000.threads.txt').read_text()
        self.assertIn('SpringBoard[27]: 1 threads', summary)
        self.assertIn('backboardd[53]: 1 threads', summary)
        self.assertIn('com.apple.coreanimation.render-server TH_WAIT,TH_UNINT', summary)
        self.assertNotIn('mediaserverd', summary)

    def test_panic_process_names(self):
        self.assertEqual(
            pull_logs.panic_process(
                'panic: userspace watchdog timeout: no successful checkins from '
                'com.apple.SpringBoard (0 induced crashes)'
            ),
            'springboard',
        )
        self.assertEqual(
            pull_logs.panic_process('panic: watchdog timeout: no checkins from watchdogd in 91 seconds'), 'watchdogd'
        )
        self.assertEqual(
            pull_logs.panic_process('panic:  watchdogd[184] exited -- exit reason namespace 2'), 'watchdogd'
        )
        self.assertIsNone(pull_logs.panic_process('panic: Kernel data abort.'))


# hekate nyx _joycon_info_dump_action's format (joycon_00 left, joycon_01 right; type 0 = none or not Horizon's).
DUMP = """[joycon_00]
type=1
mac=AA:BB:CC:00:11:22
host=98:B6:E9:12:34:56
ltk=00112233445566778899AABBCCDDEEFF

[joycon_01]
type=2
mac=AA:BB:CC:00:11:33
host=98:B6:E9:12:34:56
ltk=FFEEDDCCBBAA99887766554433221100

"""


class KindTest(unittest.TestCase):
    def setUp(self):
        self.pins = Path(tempfile.mkdtemp()) / 'pins.json'
        self.pins.write_text(
            json.dumps({'build': '24B119', 'version': '27.2', 'volumes': {'os_volume_uuid': 'd05a9d99-d227'}})
        )
        self.card = cards.Card('disk9', {}, 1 << 36)

    def test_deploys_onto_the_kind_the_build_is_for(self):
        with mock.patch.object(pull_logs, 'data_volume', return_value='disk10s1') as found:
            deploy.check_kind(self.card, str(self.pins))
        found.assert_called_once_with(self.card, 'D05A9D99-D227')

    def test_refuses_a_card_running_the_other_kind(self):
        with (
            mock.patch.object(pull_logs, 'data_volume', return_value=None),
            self.assertRaisesRegex(cards.RefusedError, r'iPadOS 27\.2 \(24B119\)'),
        ):
            deploy.check_kind(self.card, str(self.pins))

    def test_pins_without_volumes_are_not_checked(self):
        self.pins.write_text(json.dumps({'build': '21H461'}))
        with mock.patch.object(pull_logs, 'data_volume', return_value=None):
            deploy.check_kind(self.card, str(self.pins))
            deploy.check_kind(self.card, None)

    def test_snapshot_kind_is_checked_before_resolving_or_writing_the_card(self):
        package = self.pins.parent / 'package'
        package.mkdir()
        args = deploy._parser().parse_args(
            ['disk9', '--boot-package', str(package), '--ipsw', str(self.pins), '--spec', 'unused']
        )
        for build, expected in [('21H461', 'snapshot is for 21H461, not 24B119'), ('24B119', 'card resolution')]:
            (package / deployed.NAME).write_text(json.dumps({'build': build}))
            with (
                mock.patch.object(deploy.host, 'check_tools'),
                mock.patch.object(pull_logs, 'load_spec', return_value={}),
                mock.patch.object(cards, 'resolve', side_effect=cards.RefusedError('card resolution')) as resolve,
                self.assertRaisesRegex(cards.RefusedError, expected),
            ):
                deploy._checked(args, Log())
            self.assertEqual(resolve.call_count, int(build == '24B119'))

    def checked_with_a_translated_tree(self, offered: dict) -> tuple[argparse.Namespace, mock.Mock]:
        """Return deploy._checked's arguments and mount mock for a card whose translated locationd is stale.

        This build no longer trusts the card's locationd, and offers updates for the paths in `offered`.
        """
        root = self.pins.parent
        data = root / 'data'
        (data / 'Switch').mkdir(parents=True, exist_ok=True)
        stale, current = 'ac' * 20, '02' * 20
        (data / 'Switch/pretranslated.json').write_text(
            json.dumps({'files': [{'path': '/usr/libexec/locationd', 'trust': True, 'cdhash': [stale]}]})
        )
        trust = root / 'os.trustcache'
        trust.write_bytes(trust_module([bytes.fromhex(current)]))
        carried = root / 'carried'
        carried.mkdir(exist_ok=True)
        (carried / 'updates.json').write_text(json.dumps(dict.fromkeys(offered, current)))
        argv = ['disk9', '--boot-package', 'unused', '--ipsw', str(self.pins), '--spec', 'unused', '--remove-gpu']
        argv += ['--pretranslated-trust', str(trust), '--pretranslated-updates', str(carried)]
        args = deploy._parser().parse_args(argv)
        target = mock.Mock(content='Apple_APFS')
        with (
            mock.patch.object(deploy.host, 'check_tools'),
            mock.patch.object(pull_logs, 'load_spec', return_value={'volumes': {'data': {'uuid': 'data'}}}),
            mock.patch.object(cards, 'resolve', return_value=self.card),
            mock.patch.object(cards, 'check_layout_unprivileged', return_value=(mock.Mock(), target)),
            mock.patch.object(pull_logs, 'data_volume', return_value='disk9s5'),
            mock.patch.object(cards, 'mounted', return_value=contextlib.nullcontext(data)) as mounted,
            mock.patch.object(deploy.data_owner, '_owner', return_value=deploy.data_owner.Owner(0, 0, 0o40755)),
        ):
            deploy._checked(args, Log())
        return args, mounted

    def test_a_stale_translated_file_the_build_carries_is_planned_before_anything_is_written(self):
        args, mounted = self.checked_with_a_translated_tree({'/usr/libexec/locationd'})
        self.assertEqual(
            mounted.call_args_list,
            [
                mock.call('disk9s5', mock.ANY, read_only=True),
                mock.call('disk9s5', mock.ANY, read_only=True, owners=True),
            ],
        )
        self.assertEqual(args.pretranslated_wanted, {'/usr/libexec/locationd': '02' * 20})
        plan = deploy._plan(args, ['switchroot/ios/bl33.bin'], [], None)
        self.assertIn('pretranslated updates: /usr/libexec/locationd', plan)
        self.assertTrue(any(step.startswith('Data Switch/: ') for step in plan), plan)
        self.assertEqual(plan[-2:], ['boot entry, last: 1 to copy, 0 stale', 'unmount the iPad volumes and eject'])

    def test_a_stale_translated_file_the_build_does_not_carry_refuses_in_the_dry_run(self):
        with self.assertRaisesRegex(cards.RefusedError, '/usr/libexec/locationd.*--reinstall-container'):
            self.checked_with_a_translated_tree(set())

    def test_ios_17_plans_no_translated_tree(self):
        self.assertIsNone(
            deploy._parser().parse_args(['disk9', '--boot-package', 'x', '--spec', 'y']).pretranslated_trust
        )

    def test_checked_accepts_a_stage_tree_and_refuses_a_directory_without_gpu_stage(self):
        gpu_dir = self.pins.parent / 'gpu'
        gpu_dir.mkdir()
        argv = ['disk9', '--boot-package', 'unused', '--spec', 'unused', '--gpu-bundle', str(gpu_dir)]
        args = deploy._parser().parse_args(argv)
        target = mock.Mock(content='Apple_APFS')
        with (
            mock.patch.object(deploy.host, 'check_tools'),
            mock.patch.object(pull_logs, 'load_spec', return_value={'volumes': {'data': {'uuid': 'data'}}}),
            mock.patch.object(cards, 'resolve', return_value=self.card),
            mock.patch.object(cards, 'check_layout_unprivileged', return_value=(mock.Mock(), target)),
            mock.patch.object(pull_logs, 'data_volume', return_value='disk9s5'),
        ):
            with self.assertRaisesRegex(deploy.host.HostError, 'stage tree'):
                deploy._checked(args, Log())
            (gpu_dir / 'gpu.stage').write_text('# gpu stage 2 tree\n')
            deploy._checked(args, Log())


class JoyConPairingTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.fat, self.data = self.root / 'fat', self.root / 'data'
        (self.fat / 'switchroot').mkdir(parents=True)
        self.data.mkdir()

    def tearDown(self):
        self.tmp.cleanup()

    def test_dump_is_staged_read_only_and_removed_with_it(self):
        ini = self.fat / joycon_pairing.INI
        ini.write_text(DUMP)
        before = ini.stat().st_mtime_ns
        log = Log()
        pairing = joycon_pairing.read(self.fat, log)
        self.assertEqual(pairing['host'], '98:b6:e9:12:34:56')
        self.assertEqual([c['Name'] for c in pairing['controllers']], ['Joy-Con (L)', 'Joy-Con (R)'])
        self.assertEqual(pairing['controllers'][0]['LinkKey'], bytes.fromhex('00112233445566778899AABBCCDDEEFF'))
        self.assertEqual(pairing['controllers'][1]['ProductID'], 0x2007)
        self.assertEqual(ini.stat().st_mtime_ns, before)
        self.assertEqual(sorted(p.name for p in self.fat.rglob('*')), ['joycon_mac.ini', 'switchroot'])
        self.assertTrue(joycon_pairing.stage(self.data, pairing, log))
        staged = self.data / joycon_pairing.STAGED
        self.assertEqual((staged / 'host-address').read_bytes(), bytes.fromhex('98B6E9123456'))
        self.assertEqual(oct((staged / 'host-address').stat().st_mode & 0o777), '0o644')
        plist = plistlib.loads((staged / 'joycon-pairing.plist').read_bytes())
        self.assertEqual(plist['Controllers'][1]['Address'], 'aa:bb:cc:00:11:33')
        self.assertFalse(joycon_pairing.stage(self.data, pairing, log))
        ini.unlink()
        self.assertIsNone(joycon_pairing.read(self.fat, log))
        self.assertTrue(joycon_pairing.stage(self.data, None, log))
        self.assertEqual(list(staged.iterdir()), [])

    def test_unusable_entries_are_skipped(self):
        pc = DUMP.replace('type=2', 'type=0')
        other = DUMP.replace('host=98:B6:E9:12:34:56\nltk=FFEE', 'host=98:B6:E9:65:43:21\nltk=FFEE')
        for text, names in ((pc, ['Joy-Con (L)']), (other, ['Joy-Con (L)']), ('[joycon_00]\ntype=0\n', None)):
            pairing = joycon_pairing.parse(text)
            got = [c['Name'] for c in pairing['controllers']] if pairing and pairing['controllers'] else None
            self.assertEqual(got, names)


class PosterSnapshotsTest(unittest.TestCase):
    TILE = 'SNAPSHOT_GALLERY-dC(b[{{0, 0}, {720, 1280}}]-s[1.000000]-o[4]-ui[2]-ax[0]-s[0])-cP(ab).atx'

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.data = Path(self.tmp.name)
        apps = self.data / poster_snapshots.APPLICATIONS
        for uuid, identifier in (('A-SETTINGS', 'com.apple.Preferences'), ('B-POSTERBOARD', 'com.apple.PosterBoard')):
            (apps / uuid).mkdir(parents=True)
            with open(apps / uuid / poster_snapshots.METADATA, 'wb') as handle:
                plistlib.dump({'MCMMetadataIdentifier': identifier}, handle)
        self.store = apps / 'B-POSTERBOARD' / poster_snapshots.STORE / '61/Extensions'
        self.files = {}
        for bundle, kind, uuid, name in (
            ('com.apple.PridePoster.PridePosterExtension', 'descriptors', '20E10D08', self.TILE),
            ('com.apple.PridePoster.PridePosterExtension', 'descriptors', '20E10D08', 'descriptor.plist'),
            ('com.apple.WatchFacesWallpaperSupport.KaleidoscopePoster', 'staticdescriptors', 'A063BC49', self.TILE),
            (
                'com.apple.WallpaperKit.CollectionsPoster',
                'configurations',
                '2AB99B7D',
                'SNAPSHOT_GALLERY_WITH_COMPLICATIONS-x.atx',
            ),
            ('com.apple.WallpaperKit.CollectionsPoster', 'descriptors', '81552EBA', self.TILE),
            ('com.apple.EmojiPoster.EmojiPosterExtension', 'descriptors', 'B763AC6A', self.TILE),
        ):
            path = self.store / bundle / kind / uuid / 'versions/0' / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(b'atx')
            self.files[(bundle, kind, name)] = path

    def tearDown(self):
        self.tmp.cleanup()

    def test_only_the_named_extensions_descriptor_tiles_go(self):
        bundles = [
            'com.apple.PridePoster.PridePosterExtension',
            'com.apple.WatchFacesWallpaperSupport.KaleidoscopePoster',
            'com.apple.WallpaperKit.CollectionsPoster',
        ]
        log = Log()
        self.assertEqual(poster_snapshots.reset(self.data, bundles, log, dry_run=True), 3)
        self.assertTrue(all(path.exists() for path in self.files.values()))
        self.assertEqual(poster_snapshots.reset(self.data, bundles, log), 3)
        gone = {key for key, path in self.files.items() if not path.exists()}
        self.assertEqual(
            gone,
            {
                ('com.apple.PridePoster.PridePosterExtension', 'descriptors', self.TILE),
                ('com.apple.WatchFacesWallpaperSupport.KaleidoscopePoster', 'staticdescriptors', self.TILE),
                ('com.apple.WallpaperKit.CollectionsPoster', 'descriptors', self.TILE),
            },
        )
        self.assertIn('gallery snapshots: removed 1 of com.apple.PridePoster.PridePosterExtension', log.lines)
        self.assertEqual(poster_snapshots.reset(self.data, bundles, log), 0)

    def test_no_posterboard_container(self):
        log = Log()
        self.assertEqual(poster_snapshots.reset(self.root_without_posterboard(), ['x'], log), 0)
        self.assertIn('gallery snapshots: no PosterBoard container on Data', log.lines)

    def root_without_posterboard(self):
        root = self.data / 'empty'
        root.mkdir()
        return root


def _bootstrap_package(root: Path, generation: str) -> Path:
    package(root)
    directory = root / 'bootstrap'
    directory.mkdir(parents=True, exist_ok=True)
    status = (
        'Package: org.coolstar.sileo\nStatus: install ok installed\nVersion: 2.5.1\n\n'
        'Package: ellekit\nStatus: install ok installed\nVersion: 1.1\n\n'
        'Package: uikittools\nStatus: install ok installed\nVersion: 2.1\n\n'
        'Package: launchctl\nStatus: install ok installed\nVersion: 1:1.1.1\n'
    ).encode()
    with tarfile.open(directory / bootstrap.ARCHIVE, 'w') as archive:
        for name, data in (
            ('.procursus_strapped', b''),
            ('.switch-bootstrap-ready', b''),
            ('Library/dpkg/status', status),
        ):
            info = tarfile.TarInfo(name)
            info.size, info.mode = len(data), 0o644
            archive.addfile(info, io.BytesIO(data))
    helper = root / 'overlay/usr/libexec' / bootstrap.HELPER
    helper.parent.mkdir(parents=True, exist_ok=True)
    helper.write_bytes(b'helper')
    manifest = {
        'schema_version': 1,
        'archive_sha256': hashlib.sha256((directory / bootstrap.ARCHIVE).read_bytes()).hexdigest(),
        'helper_sha256': hashlib.sha256(b'helper').hexdigest(),
        'holds': list(bootstrap.HELD),
        'managed_generation': generation,
    }
    (directory / bootstrap.MANIFEST).write_text(json.dumps(manifest))
    return root


class InterruptedMigrationDeployTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def _run_redeploy(self, build: str, version: str) -> tuple[Path, Path, Path, Path]:
        generation = 'a' * 64
        pkg = _bootstrap_package(self.root / f'pkg-{build}', generation)
        data = self.root / f'data-{build}'
        fat = self.root / f'fat-{build}'
        data.mkdir()
        fat.mkdir()
        pins_file = self.root / f'pins-{build}.json'
        pins = {'build': build, 'version': version}
        pins_file.write_text(json.dumps(pins))
        bootstrap.stage(data, pkg, pins, Log())
        base = data / bootstrap.DIRECTORY / build
        (base / bootstrap_migration.RECEIPT).write_text(f'working {generation} native-migration\n')
        (base / bootstrap_migration.PENDING).unlink()
        marker = data / system_apps.MARKER
        marker.touch()
        sentinel = data / system_apps.SENTINEL
        sentinel.parent.mkdir(parents=True, exist_ok=True)
        sentinel.touch()
        store = data / 'mobile/Containers/Data/InternalDaemon/1/Library/Caches/com.apple.LaunchServices-1.csstore'
        store.parent.mkdir(parents=True, exist_ok=True)
        store.write_bytes(b'store')
        args = deploy._parser().parse_args(
            ['disk9', '--boot-package', str(pkg), '--ipsw', str(pins_file), '--spec', 'unused']
        )
        with (
            mock.patch.object(deploy.cards, 'mounted', side_effect=lambda *_, **__: contextlib.nullcontext(fat)),
            mock.patch.object(deploy.deployed, 'record'),
            mock.patch.object(deploy, '_stage_gpu'),
        ):
            not_done = deploy._write(args, data, deploy.Volumes('disk9s1', None), None, Log())
        self.assertEqual(not_done, [])
        return marker, sentinel, store, base / bootstrap_migration.PENDING

    def test_redeploy_rearms_bootstrap_and_rebuilds_launchservices_on_ios_27(self):
        marker, sentinel, store, pending = self._run_redeploy('24B119', '27.2')
        self.assertFalse(marker.exists())
        self.assertTrue(sentinel.is_file())
        self.assertFalse(store.exists())
        self.assertEqual(pending.read_text(), 'a' * 64 + '\n')

    def test_redeploy_rearms_bootstrap_and_keeps_launchservices_store_on_ios_17(self):
        marker, sentinel, store, pending = self._run_redeploy('21H461', '17.7.11')
        self.assertFalse(marker.exists())
        self.assertTrue(sentinel.is_file())
        self.assertTrue(store.is_file())
        self.assertEqual(pending.read_text(), 'a' * 64 + '\n')


class SshAuthorizedKeysDeployTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def _run_write(self, pkg: Path, data: Path, extra_args: list[str]) -> list[str]:
        fat = self.root / 'fat'
        fat.mkdir(exist_ok=True)
        args = deploy._parser().parse_args(
            ['disk9', '--boot-package', str(pkg), '--spec', 'unused', '--no-joycon-pairing', *extra_args]
        )
        with (
            mock.patch.object(deploy.cards, 'mounted', side_effect=lambda *_, **__: contextlib.nullcontext(fat)),
            mock.patch.object(deploy.deployed, 'record'),
            mock.patch.object(deploy, '_stage_gpu'),
            mock.patch.object(deploy.bootstrap, 'stage'),
        ):
            return deploy._write(args, data, deploy.Volumes('disk9s1', None), None, Log())

    def test_deploy_stages_keys_for_dev_and_removes_them_for_release(self):
        dev_pkg = self.root / 'dev-pkg'
        package(dev_pkg)
        deb = dev_pkg / ssh_keys.OVERLAY_DEB
        deb.parent.mkdir(parents=True)
        deb.write_bytes(b'switch-ssh')

        rel_pkg = self.root / 'rel-pkg'
        package(rel_pkg)

        key_blob = base64.b64encode(struct.pack('>I', 11) + b'ssh-ed25519' + b'\x07' * 32).decode('ascii')
        key_line = f'ssh-ed25519 {key_blob} dev@host'
        keys_file = self.root / 'keys.pub'
        keys_file.write_text(key_line + '\n')

        data = self.root / 'data'
        data.mkdir()

        self.assertEqual(self._run_write(dev_pkg, data, ['--ssh-authorized-keys', str(keys_file)]), [])
        staged = data / ssh_keys.STAGED
        self.assertEqual(staged.read_text(), key_line + '\n')

        self.assertEqual(self._run_write(rel_pkg, data, ['--ssh-authorized-keys', str(keys_file)]), [])
        self.assertFalse(staged.exists())

        self.assertEqual(self._run_write(dev_pkg, data, ['--ssh-authorized-keys', str(keys_file)]), [])
        self.assertTrue(staged.is_file())
        self.assertEqual(self._run_write(dev_pkg, data, ['--no-ssh-authorized-keys']), [])
        self.assertFalse(staged.exists())


if __name__ == '__main__':
    unittest.main()
