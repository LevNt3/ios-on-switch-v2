import plistlib
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

from bootstrap.signing import check_signature, sign, sign_bundle, sign_file
from tools.common import macho


class SigningTests(unittest.TestCase):
    def test_bundle_seals_resources_info_and_nested_code(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            source = work / 'source.app'
            nested = source / 'PlugIns' / 'nested.appex'
            nested.mkdir(parents=True)
            fixture = work / 'main'
            subprocess.run(
                ['/usr/bin/xcrun', '--sdk', 'macosx', 'clang', '-arch', 'arm64', '-x', 'c', '-', '-o', str(fixture)],
                input=b'int main(void) { return 0; }\n',
                capture_output=True,
                check=True,
            )
            for bundle, identifier in (
                (source, 'com.brunostjohn.switch.fixture'),
                (nested, 'com.brunostjohn.switch.plugin'),
            ):
                (bundle / 'Info.plist').write_bytes(
                    plistlib.dumps(
                        {
                            'CFBundleIdentifier': identifier,
                            'CFBundleExecutable': 'main',
                            'CFBundlePackageType': 'APPL' if bundle == source else 'XPC!',
                        }
                    )
                )
                (bundle / 'main').write_bytes(fixture.read_bytes())
                (bundle / 'main').chmod(0o755)
            (source / 'resource.txt').write_text('sealed resource')
            entitlements = work / 'entitlements.plist'
            entitlements.write_bytes(plistlib.dumps({'com.apple.private.security.no-container': True}))
            signed = sign_bundle(source, work / 'signed.app', entitlements)
            self.assertTrue((signed / '_CodeSignature/CodeResources').is_file())
            self.assertTrue((signed / 'PlugIns/nested.appex/_CodeSignature/CodeResources').is_file())
            for relative in ('Info.plist', 'resource.txt', 'PlugIns/nested.appex/main'):
                with self.subTest(relative=relative):
                    target = signed / relative
                    original = target.read_bytes()
                    target.write_bytes(original + b'changed')
                    result = subprocess.run(
                        ['/usr/bin/codesign', '--verify', '--deep', '--strict', str(signed)],
                        capture_output=True,
                        check=False,
                    )
                    self.assertNotEqual(result.returncode, 0)
                    target.write_bytes(original)

    def test_entitlements_for_a_member_that_is_not_an_image_fail(self):
        member = tarfile.TarInfo('var/jb/usr/sbin/sshd')
        with tempfile.TemporaryDirectory() as temporary, self.assertRaisesRegex(ValueError, 'var/jb/usr/sbin/sshd'):
            sign(
                {member.name: (member, b'#!/bin/sh\n')}, Path(temporary), {member.name: {'platform-application': True}}
            )

    def test_platform_application_requirement_rejects_missing_or_false_entitlement(self):
        with tempfile.TemporaryDirectory() as temporary:
            work = Path(temporary)
            binary = work / 'tool'
            subprocess.run(
                ['/usr/bin/xcrun', '--sdk', 'macosx', 'clang', '-arch', 'arm64', '-x', 'c', '-', '-o', str(binary)],
                input=b'int main(void) { return 0; }\n',
                capture_output=True,
                check=True,
            )
            entitlements = work / 'entitlements.plist'
            for values in ({'com.apple.private.security.no-container': True}, {'platform-application': False}):
                entitlements.write_bytes(plistlib.dumps(values))
                sign_file(binary, entitlements=entitlements)
                data = binary.read_bytes()
                image = macho.macho(data)
                check_signature(data, image)
                with self.assertRaisesRegex(ValueError, 'platform-application'):
                    check_signature(data, image, require_platform_application=True)
            entitlements.write_bytes(plistlib.dumps({'platform-application': True}))
            sign_file(binary, entitlements=entitlements)
            data = binary.read_bytes()
            check_signature(data, macho.macho(data), require_platform_application=True)


if __name__ == '__main__':
    unittest.main()
