import argparse
import hashlib
import plistlib
import struct
import subprocess
from pathlib import Path

from tools.trustcache.trustcache import trust_module

LABEL = 'com.brunostjohn.switch.bootstrap'
JOB_PATH = f'/System/Library/LaunchDaemons/{LABEL}.plist'
APPS_LABEL = 'com.brunostjohn.switch.bootstrap-apps'
APPS_JOB_PATH = f'/System/Library/LaunchDaemons/{APPS_LABEL}.plist'
SDWAKE_LABEL = 'com.brunostjohn.switch.sdwake'
SDWAKE_JOB_PATH = f'/System/Library/LaunchDaemons/{SDWAKE_LABEL}.plist'
SAPD_LABEL = 'com.brunostjohn.switch.sapd'
SAPD_JOB_PATH = f'/System/Library/LaunchDaemons/{SAPD_LABEL}.plist'
FAIRPLAYD_PREFIX = 'com.apple.fairplayd.'
FAIRPLAYD_THROTTLE = 600
SDWAKE_MATCH = {
    'com.apple.iokit.matching': {
        'com.brunostjohn.switch.sdwake.shared-volume': {
            'IOMatchLaunchStream': True,
            'IOProviderClass': 'IOMedia',
            'IOParentMatch': {
                'IOProviderClass': 'IOBlockStorageDevice',
                'IONameMatch': 'SwitchSDSharedVolume',
            },
        }
    }
}


def quiet_fairplayd_jobs(jobs: dict) -> None:
    for entry in jobs.values():
        label = entry.get('Label')
        if isinstance(label, str) and label.startswith(FAIRPLAYD_PREFIX):
            entry['KeepAlive'] = False
            entry['ThrottleInterval'] = FAIRPLAYD_THROTTLE


def add_bootstrap_jobs(
    catalog: bytes, job: dict, apps_job: dict, sdwake_job: dict | None = None, sapd_job: dict | None = None
) -> bytes:
    if (
        job.get('Label') != LABEL
        or job.get('ProgramArguments') != ['/usr/libexec/switch-bootstrap']
        or job.get('UserName') != 'root'
        or job.get('RunAtLoad') is not True
    ):
        raise ValueError('invalid bootstrap LaunchDaemon')
    if (
        apps_job.get('Label') != APPS_LABEL
        or apps_job.get('ProgramArguments') != ['/usr/libexec/switch-appregd', '--bootstrap-service']
        or apps_job.get('UserName') != 'mobile'
        or apps_job.get('MachServices') != {APPS_LABEL: True}
        or apps_job['MachServices'][APPS_LABEL] is not True
        or apps_job.get('RunAtLoad', False) is not False
        or apps_job.get('KeepAlive', False) is not False
    ):
        raise ValueError('invalid bootstrap app registration LaunchDaemon')
    entries = [(JOB_PATH, job), (APPS_JOB_PATH, apps_job)]
    if sdwake_job is not None:
        if (
            sdwake_job.get('Label') != SDWAKE_LABEL
            or sdwake_job.get('ProgramArguments') != ['/usr/libexec/switch-sdwake']
            or sdwake_job.get('UserName') != 'root'
            or sdwake_job.get('LaunchEvents') != SDWAKE_MATCH
            or sdwake_job.get('RunAtLoad', False) is not False
            or sdwake_job.get('KeepAlive', False) is not False
        ):
            raise ValueError('invalid shared SD wake LaunchDaemon')
        entries.append((SDWAKE_JOB_PATH, sdwake_job))
    if sapd_job is not None:
        if (
            sapd_job.get('Label') != SAPD_LABEL
            or sapd_job.get('ProgramArguments') != ['/usr/libexec/sapd']
            or sapd_job.get('UserName') != 'root'
            or sapd_job.get('RunAtLoad', False) is not False
            or sapd_job.get('MachServices') != {SAPD_LABEL: True}
            or sapd_job['MachServices'].get(SAPD_LABEL) is not True
            or sapd_job.get('KeepAlive') != {'SuccessfulExit': False}
        ):
            raise ValueError('invalid SAP daemon LaunchDaemon')
        entries.append((SAPD_JOB_PATH, sapd_job))
    value = plistlib.loads(catalog, fmt=plistlib.FMT_BINARY)
    jobs = value['LaunchDaemons']
    if not isinstance(jobs, dict) or not jobs or any(not isinstance(existing, dict) for existing in jobs.values()):
        raise ValueError('invalid native launchd catalogue')
    for path, entry in entries:
        if path in jobs or any(existing.get('Label') == entry['Label'] for existing in jobs.values()):
            raise ValueError(f'{entry["Label"]} is already in the native catalogue')
        jobs[path] = entry
    quiet_fairplayd_jobs(jobs)
    return plistlib.dumps(value, fmt=plistlib.FMT_BINARY, sort_keys=False)


def read_pinned_catalog(catalog_path: Path, signature_path: Path, catalog_hash: str, signature_hash: str) -> bytes:
    catalog = catalog_path.read_bytes()
    signature = signature_path.read_bytes()
    if hashlib.sha256(catalog).hexdigest() != catalog_hash or hashlib.sha256(signature).hexdigest() != signature_hash:
        raise ValueError('native launchd catalogue or detached signature differs from the IPSW pins')
    return catalog


CATALOG_IDENTIFIER = b'com.brunostjohn.switch.launchd-catalog'


def detached_cdhash(blob: bytes, expected_size: int | None = None) -> bytes:
    """Parse and validate a detached ad-hoc SHA-256 4 KiB-paged SuperBlob and return its 20-byte CDHash."""
    if len(blob) < 12:
        raise ValueError('launchd catalogue signature is truncated')
    magic, length, count = struct.unpack_from('>III', blob, 0)
    if magic == 0xFADE0CC1:
        if length > len(blob) or count != 1 or 20 > length:
            raise ValueError('launchd catalogue detached wrapper is invalid')
        _, inner_off = struct.unpack_from('>II', blob, 12)
        if inner_off + 12 > length:
            raise ValueError('launchd catalogue embedded superblob offset is invalid')
        blob = blob[inner_off:length]
        magic, length, count = struct.unpack_from('>III', blob, 0)
    if magic != 0xFADE0CC0 or length > len(blob) or 12 + 8 * count > length:
        raise ValueError('launchd catalogue signature is not a valid SuperBlob')
    code_dir = None
    for index in range(count):
        slot, offset = struct.unpack_from('>II', blob, 12 + 8 * index)
        if offset + 8 > length:
            raise ValueError('launchd catalogue signature slot is out of bounds')
        smagic, slen = struct.unpack_from('>II', blob, offset)
        if slen < 8 or offset + slen > length:
            raise ValueError('launchd catalogue signature slot length is invalid')
        if slot == 0 and smagic == 0xFADE0C02:
            code_dir = blob[offset : offset + slen]
        elif slot == 0x10000 and slen != 8:
            raise ValueError('launchd catalogue signature is not ad hoc')
    if code_dir is None or len(code_dir) < 44:
        raise ValueError('launchd catalogue signature lacks a CodeDirectory')
    _ver, flags, _hash_off, ident_off, _n_special, _n_code, code_limit, hash_size, hash_type, _platform, page_size = (
        struct.unpack_from('>IIIIIIIBBBB', code_dir, 8)
    )
    if not (flags & 0x2) or hash_type != 2 or hash_size != 32 or page_size != 12:
        raise ValueError('launchd catalogue signature is not generic, ad hoc and SHA-256 with 4 KiB pages')
    if expected_size is not None and code_limit != expected_size:
        raise ValueError('launchd catalogue signature code limit does not match catalogue size')
    if not 40 <= ident_off < len(code_dir) or code_dir[ident_off:].split(b'\0', 1)[0] != CATALOG_IDENTIFIER:
        raise ValueError('launchd catalogue signature has unexpected identifier')
    return hashlib.sha256(code_dir).digest()[:20]


def sign_catalog(catalog: Path, signature: Path) -> bytes:
    codesign = '/usr/bin/codesign'
    subprocess.run(
        [
            codesign,
            '--sign',
            '-',
            '--identifier',
            CATALOG_IDENTIFIER.decode(),
            '--options',
            'runtime',
            '--timestamp=none',
            '--pagesize',
            '4096',
            '--digest-algorithm',
            'sha256',
            '--detached',
            str(signature),
            str(catalog),
        ],
        check=True,
        capture_output=True,
    )
    subprocess.run(
        [codesign, '--verify', '--strict', '--detached', str(signature), str(catalog)],
        check=True,
        capture_output=True,
    )
    return detached_cdhash(signature.read_bytes(), catalog.stat().st_size)


def main() -> None:
    parser = argparse.ArgumentParser()
    for name in (
        'native-catalog',
        'native-signature',
        'job',
        'apps-job',
        'sdwake-job',
        'sapd-job',
        'catalog',
        'signature',
        'trust',
        'digest',
    ):
        parser.add_argument('--' + name, type=Path, required=True)
    for name in ('catalog-sha256', 'signature-sha256'):
        parser.add_argument('--' + name, required=True)
    args = parser.parse_args()
    job = plistlib.loads(args.job.read_bytes())
    apps_job = plistlib.loads(args.apps_job.read_bytes())
    sdwake_job = plistlib.loads(args.sdwake_job.read_bytes())
    sapd_job = plistlib.loads(args.sapd_job.read_bytes())
    catalog = read_pinned_catalog(
        args.native_catalog, args.native_signature, args.catalog_sha256, args.signature_sha256
    )
    args.catalog.parent.mkdir(parents=True, exist_ok=True)
    revised = add_bootstrap_jobs(catalog, job, apps_job, sdwake_job, sapd_job)
    args.catalog.write_bytes(revised)
    cdhash = sign_catalog(args.catalog, args.signature)
    args.digest.write_bytes(hashlib.sha256(revised).digest() + hashlib.sha256(args.signature.read_bytes()).digest())
    # The native catalogue's static trust entry has category 2 and no flags.
    args.trust.write_bytes(trust_module([(cdhash, 0, 2)]))


if __name__ == '__main__':
    try:
        main()
    except subprocess.CalledProcessError as error:
        detail = error.stderr or error.stdout
        raise SystemExit(
            detail.decode(errors='replace') if isinstance(detail, bytes) else detail or str(error)
        ) from None
    except (KeyError, OSError, TypeError, ValueError) as error:
        raise SystemExit(str(error)) from None
