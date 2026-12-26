"""Parity test: pure-Python ptrauth string discriminators against clang -arch arm64e."""

import os
import subprocess
import sys
import tempfile
import unittest

import ptrauth_disc

SAMPLES = [
    '',
    'a',
    'ab',
    'abc',
    'abcd',
    'abcde',
    'abcdef',
    'abcdefg',
    'abcdefgh',
    'abcdefghi',
    'x' * 255,
    'x' * 256,
    'x' * 263,
    '_ZN8OSObject7releaseEv',
    '_ZN8OSObject6retainEv',
    '_ZN8OSObject4freeEv',
    '_ZN8OSObjectD1Ev',
    '_ZN8OSObjectD0Ev',
    '_ZNK8OSObject12getMetaClassEv',
    '_ZNK8OSObject14getRetainCountEv',
    '_ZNK8OSObject9isEqualToEPK15OSMetaClassBase',
    '_ZNK8OSObject9serializeEP11OSSerialize',
    '_ZN9IOService5startEPS_',
    '_ZN9IOService4stopEPS_',
    '_ZN9IOService5probeEPS_Pi',
    '_ZN9IOService6attachEPS_',
    '_ZN9IOService6detachEPS_',
    '_ZN9IOService4initEP12OSDictionary',
    '_ZN9IOService9terminateEj',
    '_ZN9IOService7messageEjPS_Pv',
    '_ZN9IOService13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient',
    '_ZN9IOService16setPowerStateEmPS_',
    '_ZN12IOUserClient14externalMethodEjP25IOExternalMethodArgumentsP24IOExternalMethodDispatchP8OSObjectPv',
    '_ZN12IOUserClient11clientCloseEv',
    '_ZN12IOUserClient10clientDiedEv',
    '_ZN12IOUserClient20clientMemoryForTypeEjPjPP18IOMemoryDescriptor',
    '_ZN10IOWorkLoop14addEventSourceEP13IOEventSource',
    '_ZN10IOWorkLoop17removeEventSourceEP13IOEventSource',
    '_ZN13IOEventSource14checkForWorkEv',
    '_ZN13IOEventSource6enableEv',
    '_ZN13IOEventSource7disableEv',
    '_ZN13IOCommandGate9runActionEPFiP8OSObjectPvS2_S2_S2_ES2_S2_S2_S2_',
    '_ZN18IOMemoryDescriptor7prepareEj',
    '_ZN18IOMemoryDescriptor8completeEj',
    '_ZN18IOMemoryDescriptor11withAddressEPvmj',
    '_ZN24IOBufferMemoryDescriptor12withCapacityEmjb',
    '_ZN11OSMetaClassC1EPKcPKS_j',
    '_ZNK11OSMetaClass5allocEv',
    '_ZN12OSDictionary9setObjectEPK8OSSymbolPK15OSMetaClassBase',
    '_ZN7OSArray9setObjectEPK15OSMetaClassBase',
    '_ZN8OSString11withCStringEPKc',
    '_ZN8OSSymbol11withCStringEPKc',
    '_ZN8OSNumber10withNumberEyj',
    '_ZN6OSData9withBytesEPKvj',
    '_ZN16IOPlatformExpert14getModelNameEPci',
    '_ZN17IORegistryEntry11setPropertyEPK8OSSymbolP8OSObject',
    '_ZN14IOPCIDevice13configRead32E15IOPCIAddressSpaceh',
    '_ZN15IOInterruptEventSource18interruptOccurredEPvP9IOServicei',
] + [f'_ZN{len(f"SwitchClass{i}")}SwitchClass{i}{len(f"vmethod_{i}")}vmethod_{i}Ev' for i in range(20)]


class PtrauthDiscTest(unittest.TestCase):
    def test_matches_clang_arm64e(self) -> None:
        clang = sys.argv[1] if len(sys.argv) > 1 else 'clang'
        sdk = sys.argv[2] if len(sys.argv) > 2 else ''
        cmd = [clang] + (['-isysroot', sdk] if sdk else []) + ['-arch', 'arm64e', '-O0']
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, 'disc.c')
            exe = os.path.join(tmp, 'disc')
            with open(src, 'w') as f:
                f.write('#include <stdio.h>\nint main(void) {\n')
                for name in SAMPLES:
                    lit = name.replace('\\', '\\\\').replace('"', '\\"')
                    f.write(f'printf("%u\\n", (unsigned)__builtin_ptrauth_string_discriminator("{lit}"));\n')
                f.write('return 0;\n}\n')
            subprocess.run([*cmd, '-o', exe, src], check=True)
            expected = [int(v) for v in subprocess.run([exe], capture_output=True, text=True, check=True).stdout.split()]
        got = ptrauth_disc.discriminators(SAMPLES)
        self.assertEqual(len(expected), len(SAMPLES))
        for name, want in zip(SAMPLES, expected, strict=True):
            with self.subTest(name=name):
                self.assertEqual(got[name], want)
                self.assertEqual(ptrauth_disc.discriminator(name), want)
                self.assertGreaterEqual(want, 1)
                self.assertLessEqual(want, 0xFFFF)


if __name__ == '__main__':
    unittest.main(argv=sys.argv[:1])
