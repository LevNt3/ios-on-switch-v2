import hashlib
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from launchd_catalog import (
    APPS_JOB_PATH,
    APPS_LABEL,
    FAIRPLAYD_THROTTLE,
    JOB_PATH,
    LABEL,
    SAPD_JOB_PATH,
    SDWAKE_JOB_PATH,
    add_bootstrap_jobs,
    detached_cdhash,
    read_pinned_catalog,
    sign_catalog,
)


class LaunchdCatalogTest(unittest.TestCase):
    def setUp(self):
        self.native = {
            'AppExtensions': {'some-extension': {'Path': '/System/Library/test'}},
            'LaunchDaemons': {'/System/Library/LaunchDaemons/apple.plist': {'Label': 'com.apple.fixture'}},
            'SystemLibraryTreeState': {'marker': b'bytes'},
        }
        self.catalog = plistlib.dumps(self.native, fmt=plistlib.FMT_BINARY)
        self.job = {
            'Label': LABEL,
            'ProgramArguments': ['/usr/libexec/switch-bootstrap'],
            'UserName': 'root',
            'RunAtLoad': True,
        }
        service = Path('drivers/SwitchAppRegistration/com.brunostjohn.switch.bootstrap-apps.plist')
        self.apps_job = plistlib.loads(service.read_bytes())
        sdwake = Path('drivers/NativeSwitchBlock/helper/com.brunostjohn.switch.sdwake.plist')
        self.sdwake_job = plistlib.loads(sdwake.read_bytes())

    def test_existing_catalogue_entries_are_kept(self):
        result = add_bootstrap_jobs(self.catalog, self.job, self.apps_job, self.sdwake_job)
        self.assertEqual(result, add_bootstrap_jobs(self.catalog, self.job, self.apps_job, self.sdwake_job))
        value = plistlib.loads(result, fmt=plistlib.FMT_BINARY)
        self.assertEqual(value['LaunchDaemons'].pop(JOB_PATH), self.job)
        self.assertEqual(value['LaunchDaemons'].pop(APPS_JOB_PATH), self.apps_job)
        self.assertEqual(value['LaunchDaemons'].pop(SDWAKE_JOB_PATH), self.sdwake_job)
        self.assertEqual(value, self.native)

    def test_existing_label_cannot_be_replaced_through_another_path(self):
        for existing in (self.job, self.apps_job, self.sdwake_job):
            self.native['LaunchDaemons']['/existing.plist'] = existing
            with (
                self.subTest(label=existing['Label']),
                self.assertRaisesRegex(ValueError, 'already in the native catalogue'),
            ):
                add_bootstrap_jobs(
                    plistlib.dumps(self.native, fmt=plistlib.FMT_BINARY), self.job, self.apps_job, self.sdwake_job
                )

    def test_sapd_job_is_mobile_and_kept_alive(self):
        sapd = plistlib.loads(Path('drivers/SwitchFairPlay/com.brunostjohn.switch.sapd.plist').read_bytes())
        result = add_bootstrap_jobs(self.catalog, self.job, self.apps_job, self.sdwake_job, sapd)
        jobs = plistlib.loads(result, fmt=plistlib.FMT_BINARY)['LaunchDaemons']
        self.assertEqual(jobs.pop(SAPD_JOB_PATH), sapd)
        for change in (
            {'UserName': 'mobile'},
            {'ProgramArguments': ['/usr/libexec/other']},
            {'RunAtLoad': True},
            {'KeepAlive': False},
            {'MachServices': {}},
            {'MachServices': {'com.brunostjohn.switch.sapd': 1}},
        ):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, 'invalid SAP daemon'):
                add_bootstrap_jobs(self.catalog, self.job, self.apps_job, self.sdwake_job, sapd | change)

    def test_app_registration_job_is_mobile_and_on_demand(self):
        for change in (
            {'UserName': 'root'},
            {'MachServices': {APPS_LABEL: 1}},
            {'MachServices': {APPS_LABEL: True, 'other.service': True}},
            {'ProgramArguments': ['/usr/libexec/switch-appregd']},
            {'RunAtLoad': True},
            {'KeepAlive': True},
        ):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, 'invalid bootstrap app registration'):
                add_bootstrap_jobs(self.catalog, self.job, self.apps_job | change, self.sdwake_job)

    def test_sdwake_job_is_root_and_iokit_event_driven(self):
        for change in (
            {'UserName': 'mobile'},
            {'ProgramArguments': ['/usr/libexec/other']},
            {'LaunchEvents': {}},
            {'RunAtLoad': True},
            {'KeepAlive': True},
        ):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, 'invalid shared SD wake'):
                add_bootstrap_jobs(self.catalog, self.job, self.apps_job, self.sdwake_job | change)

    def test_fairplayd_jobs_are_throttled_without_affecting_other_daemons(self):
        self.native['LaunchDaemons']['/System/Library/LaunchDaemons/com.apple.fairplayd.A2.plist'] = {
            'Label': 'com.apple.fairplayd.A2',
            'KeepAlive': True,
            'MachServices': {'com.apple.fairplayd.versioned': True},
        }
        self.native['LaunchDaemons']['/System/Library/LaunchDaemons/com.apple.fairplaydeviceidentityd.plist'] = {
            'Label': 'com.apple.fairplaydeviceidentityd',
            'KeepAlive': True,
        }
        result = add_bootstrap_jobs(
            plistlib.dumps(self.native, fmt=plistlib.FMT_BINARY), self.job, self.apps_job, self.sdwake_job
        )
        jobs = plistlib.loads(result, fmt=plistlib.FMT_BINARY)['LaunchDaemons']
        fairplay = jobs['/System/Library/LaunchDaemons/com.apple.fairplayd.A2.plist']
        self.assertIs(fairplay['KeepAlive'], False)
        self.assertEqual(fairplay['ThrottleInterval'], FAIRPLAYD_THROTTLE)
        self.assertEqual(fairplay['MachServices'], {'com.apple.fairplayd.versioned': True})
        identity = jobs['/System/Library/LaunchDaemons/com.apple.fairplaydeviceidentityd.plist']
        self.assertIs(identity['KeepAlive'], True)
        self.assertNotIn('ThrottleInterval', identity)

    def test_both_input_files_must_match_their_pins(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            catalogue = root / 'launchd.plist'
            catalogue.write_bytes(self.catalog)
            signature = root / 'launchd.plist.sig'
            signature.write_bytes(b'native signature')
            catalog_hash = hashlib.sha256(self.catalog).hexdigest()
            signature_hash = hashlib.sha256(b'native signature').hexdigest()
            self.assertEqual(read_pinned_catalog(catalogue, signature, catalog_hash, signature_hash), self.catalog)
            with self.assertRaisesRegex(ValueError, 'differs from the IPSW pins'):
                read_pinned_catalog(catalogue, signature, 'bad', signature_hash)
            signature.write_bytes(b'altered signature')
            with self.assertRaisesRegex(ValueError, 'differs from the IPSW pins'):
                read_pinned_catalog(catalogue, signature, catalog_hash, signature_hash)

    @unittest.skipUnless(sys.platform == 'darwin', 'codesign is macOS-only')
    def test_detached_cdhash_matches_codesign_display(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            catalogue = root / 'launchd.plist'
            signature = root / 'launchd.plist.sig'
            catalogue.write_bytes(self.catalog)
            cdhash = sign_catalog(catalogue, signature)
            info = subprocess.run(
                ['/usr/bin/codesign', '--display', '--verbose=5', '--detached', str(signature), str(catalogue)],
                check=True,
                capture_output=True,
                text=True,
            ).stderr
            match = re.search(r'^CDHash=([a-f0-9]{40})$', info, re.MULTILINE)
            self.assertIsNotNone(match)
            self.assertEqual(cdhash.hex(), match[1])
            with self.assertRaisesRegex(ValueError, 'code limit'):
                detached_cdhash(signature.read_bytes(), len(self.catalog) + 1)
            with self.assertRaisesRegex(ValueError, 'SuperBlob'):
                detached_cdhash(b'\x00' * 32, len(self.catalog))


if __name__ == '__main__':
    unittest.main()
