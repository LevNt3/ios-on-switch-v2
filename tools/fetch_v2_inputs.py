#!/usr/bin/env python3
"""Download, verify, and unpack Linux-accessible Stage 1 Switch V2 inputs into ./build-inputs/.

Staged layout under --out (default ./build-inputs):
  release-inputs/    extracted image-inputs.tar (when a GitHub Release or --release-dir is available)
  sd-base/           extracted sd.zip (install-ios.bin, ios.ini, bl31.bin, bootlogo.bmp, icon)
  ipsw-21H461/       21H461 kernelcache.decompressed, device_tree.adt, static/cryptex trustcaches
  iowa.dtb           Switch V2 (Iowa / tegra210b01-odin, sku=1) FDT extracted from nx-plat.dtimg
  tools/lzfse        Linux LZFSE CLI compiled from lzfse-1.0 source tarball
"""

from __future__ import annotations

import argparse
import ast
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile
import urllib.error
import urllib.request
import zipfile
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
LINEAGE_BUILDS_API = 'https://download.lineageos.org/api/v2/devices/nx_tab/builds'
DEFAULT_DTIMG_URL = 'https://mirrorbits.lineageos.org/full/nx_tab/20261122/nx-plat.dtimg'
DEFAULT_DTIMG_SHA256 = '7c50d77302f542957a2c438e7346f6ea13531a7657f83c3276fab29a04dc48c0'
LZFSE_URL = 'https://github.com/lzfse/lzfse/archive/refs/tags/lzfse-1.0.tar.gz'
LZFSE_SHA256 = 'cf85f373f09e9177c0b21dbfbb427efaedc02d035d2aade65eb58a3cbf9ad267'

DT_TABLE_MAGIC = 0xD7B7AB1E
FDT_MAGIC = 0xD00DFEED
FDT_MAX_BYTES = 0x38000
OLED_DTB_SHA256 = 'a806b66975040d7a8ba7c04c4f173a657b610a90868eab9d0efa806c8350ce63'


def _read_module_version() -> str:
    text = (REPO_ROOT / 'MODULE.bazel').read_text()
    m = re.search(r'version\s*=\s*"([^"]+)"', text)
    if not m:
        raise ValueError('Could not read module version from MODULE.bazel')
    return m.group(1)


def _read_21h461_pins() -> dict:
    tree = ast.parse((REPO_ROOT / 'ipsw/pins.bzl').read_text())
    for node in tree.body:
        if isinstance(node, ast.Assign) and len(node.targets) == 1:
            target = node.targets[0]
            if isinstance(target, ast.Name) and target.id == 'IPSWS':
                data = ast.literal_eval(node.value)
                return data['21H461']
    raise ValueError('IPSWS["21H461"] not found in ipsw/pins.bzl')


class _StripAuthRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        new_req = super().redirect_request(req, fp, code, msg, headers, newurl)
        if new_req is not None and new_req.host != req.host:
            new_req.remove_header('Authorization')
        return new_req


_OPENER = urllib.request.build_opener(_StripAuthRedirectHandler())


def _http_get(url: str, headers: dict[str, str] | None = None) -> bytes:
    req = urllib.request.Request(url, headers={'User-Agent': 'switch-v2-input-fetcher/1.0', **(headers or {})})
    with _OPENER.open(req, timeout=120) as resp:
        return resp.read()


def _download_file(url: str, dest: Path, expected_sha256: str | None = None, headers: dict[str, str] | None = None) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file() and expected_sha256:
        if hashlib.sha256(dest.read_bytes()).hexdigest() == expected_sha256:
            return
    part = dest.with_suffix(dest.suffix + '.part')
    req = urllib.request.Request(url, headers={'User-Agent': 'switch-v2-input-fetcher/1.0', **(headers or {})})
    h = hashlib.sha256()
    with _OPENER.open(req, timeout=300) as resp, part.open('wb') as out:
        while True:
            chunk = resp.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
            out.write(chunk)
    digest = h.hexdigest()
    if expected_sha256 and digest != expected_sha256:
        part.unlink(missing_ok=True)
        raise SystemExit(f'{url}: SHA-256 mismatch ({digest} != {expected_sha256})')
    part.replace(dest)


def _safe_extract_tar(archive: Path, dest: Path) -> None:
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True, exist_ok=True)
    root = dest.resolve()
    with tarfile.open(archive) as tf:
        for member in tf.getmembers():
            target = (root / member.name).resolve()
            if target != root and root not in target.parents:
                raise SystemExit(f'unsafe tar entry path: {member.name}')
        tf.extractall(dest, filter='data')


def _safe_extract_zip(archive: Path, dest: Path) -> None:
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True, exist_ok=True)
    root = dest.resolve()
    with zipfile.ZipFile(archive) as zf:
        for info in zf.infolist():
            target = (root / info.filename).resolve()
            if target != root and root not in target.parents:
                raise SystemExit(f'unsafe zip entry path: {info.filename}')
        zf.extractall(dest)


def _github_token() -> str | None:
    for var in ('GITHUB_TOKEN', 'GH_TOKEN'):
        val = os.environ.get(var, '').strip()
        if val:
            return val
    if shutil.which('gh'):
        res = subprocess.run(['gh', 'auth', 'token'], capture_output=True, text=True, check=False)
        if res.returncode == 0 and res.stdout.strip():
            return res.stdout.strip()
    return None


def _parse_sha256sums(text: str) -> dict[str, str]:
    sums = {}
    for line in text.splitlines():
        parts = line.replace('\t', ' ').split()
        if len(parts) == 2:
            sums[parts[1].lstrip('*')] = parts[0].lower()
    return sums


def _missing_release_inputs(release_dir: Path, version: str) -> list[str]:
    ns: dict = {}
    exec((REPO_ROOT / 'boot/overlay.bzl').read_text(encoding='utf-8'), ns)
    overlay_binaries = ns['OVERLAY_BINARIES']
    bootstrap_packages = ns['BOOTSTRAP_PACKAGES']

    img_name = f'ios-on-switch-lmao-{version}-image-inputs.tar'
    sd_name = f'ios-on-switch-lmao-{version}-sd.zip'
    missing: list[str] = []
    if not (release_dir / img_name).is_file():
        missing.append(img_name)
    if not (release_dir / sd_name).is_file():
        missing.append(sd_name)
    if missing:
        return missing

    required_inputs = [
        'gpu/trust.json',
        'gpu/TegraGM20BMetal.trustcache',
        'kernel/kernel.macho',
        'kernel/prelink.json',
        'loader/loader.uboot.bin',
        'loader/constants.json',
        'bootstrap/payload.tar',
        'bootstrap/manifest.json',
        *(f'bootstrap/packages/{pkg}.deb' for pkg in bootstrap_packages),
        *(f'overlay/{src}' for src in overlay_binaries.values()),
    ]
    with tarfile.open(release_dir / img_name) as tf:
        got_inputs = {m.name.lstrip('./') for m in tf.getmembers()}
    with zipfile.ZipFile(release_dir / sd_name) as zf:
        got_sd = {name.lstrip('./') for name in zf.namelist()}

    missing.extend(f'inputs/{p}' for p in required_inputs if p not in got_inputs)
    if 'bootloader/payloads/install-ios.bin' not in got_sd:
        missing.append('sd/bootloader/payloads/install-ios.bin')
    return missing


def _unpack_release_dir(release_dir: Path, version: str, out_dir: Path) -> None:
    sums_path = release_dir / 'SHA256SUMS'
    if not sums_path.is_file():
        raise SystemExit(f'{release_dir}: missing SHA256SUMS')
    sums = _parse_sha256sums(sums_path.read_text())

    img_name = f'ios-on-switch-lmao-{version}-image-inputs.tar'
    sd_name = f'ios-on-switch-lmao-{version}-sd.zip'
    for name in (img_name, sd_name):
        if name not in sums:
            raise SystemExit(f'SHA256SUMS missing {name}')
        path = release_dir / name
        if not path.is_file():
            raise SystemExit(f'{release_dir}: missing {name}')
        got = hashlib.sha256(path.read_bytes()).hexdigest()
        if got != sums[name]:
            raise SystemExit(f'{path}: SHA-256 mismatch ({got} != {sums[name]})')

    missing = _missing_release_inputs(release_dir, version)
    if missing:
        preview = ', '.join(missing[:8])
        raise SystemExit(f'{release_dir}: release archive missing {len(missing)} required paths ({preview})')

    _safe_extract_tar(release_dir / img_name, out_dir / 'release-inputs')
    _safe_extract_zip(release_dir / sd_name, out_dir / 'sd-base')

    for req in (
        out_dir / 'release-inputs/kernel/kernel.macho',
        out_dir / 'release-inputs/kernel/prelink.json',
        out_dir / 'release-inputs/gpu/TegraGM20BMetal.trustcache',
        out_dir / 'release-inputs/overlay/build/switch-apps/SwitchInstaller.ipa',
        out_dir / 'release-inputs/bootstrap/manifest.json',
        out_dir / 'sd-base/bootloader/payloads/install-ios.bin',
        out_dir / 'sd-base/bootloader/ini/ios.ini',
        out_dir / 'sd-base/switchroot/ios/bl31.bin',
    ):
        if not req.is_file():
            raise SystemExit(f'extracted release archive missing expected file: {req}')
    print(f'[release] Verified and extracted {img_name} -> release-inputs/, {sd_name} -> sd-base/')


def fetch_release(
    *,
    repo: str,
    version: str,
    out_dir: Path,
    local_dir: Path | None,
    allow_missing: bool,
) -> bool:
    if local_dir:
        _unpack_release_dir(local_dir, version, out_dir)
        return True

    downloads = out_dir / 'downloads/release'
    downloads.mkdir(parents=True, exist_ok=True)
    img_name = f'ios-on-switch-lmao-{version}-image-inputs.tar'
    sd_name = f'ios-on-switch-lmao-{version}-sd.zip'

    # Try published GitHub Release first (version tag, then latest release tag).
    candidate_bases = [f'https://github.com/{repo}/releases/download/{version}']
    try:
        latest = json.loads(_http_get(f'https://api.github.com/repos/{repo}/releases/latest'))
        if isinstance(latest, dict) and latest.get('tag_name'):
            candidate_bases.append(f'https://github.com/{repo}/releases/download/{latest["tag_name"]}')
    except (urllib.error.HTTPError, urllib.error.URLError):
        pass

    for base in candidate_bases:
        try:
            sums_bytes = _http_get(base + '/SHA256SUMS')
        except urllib.error.HTTPError as err:
            if err.code == 404:
                continue
            raise
        sums_text = sums_bytes.decode('utf-8')
        sums = _parse_sha256sums(sums_text)
        (downloads / 'SHA256SUMS').write_text(sums_text)
        for name in (img_name, sd_name):
            _download_file(f'{base}/{name}', downloads / name, expected_sha256=sums.get(name))
        _unpack_release_dir(downloads, version, out_dir)
        return True

    # Fallback: newest compatible GitHub Actions release-assets artifact (requires GitHub token).
    token = _github_token()
    if token:
        try:
            headers = {'Authorization': f'Bearer {token}', 'Accept': 'application/vnd.github+json'}
            data = json.loads(
                _http_get(
                    f'https://api.github.com/repos/{repo}/actions/artifacts?name=release-assets&per_page=30', headers
                )
            )
            artifacts = []
            seen_runs: set[int] = set()
            for a in data.get('artifacts', []):
                if a.get('expired'):
                    continue
                run_id = a.get('workflow_run', {}).get('id')
                if run_id and run_id not in seen_runs:
                    seen_runs.add(run_id)
                    artifacts.append(a)
            for art in artifacts[:5]:
                run_id = art['workflow_run']['id']
                branch = art['workflow_run'].get('head_branch', '?')
                art_zip = downloads / f'release-assets-{run_id}.zip'
                print(f'[release] Fetching CI artifact release-assets (run {run_id}, branch {branch})...')
                _download_file(art['archive_download_url'], art_zip, headers={'Authorization': f'Bearer {token}'})
                unpacked = downloads / f'ci-artifact-{run_id}'
                _safe_extract_zip(art_zip, unpacked)
                missing = _missing_release_inputs(unpacked, version)
                if missing:
                    print(
                        f'[release] Skipping run {run_id} (missing {len(missing)} required paths, e.g. {missing[0]}).'
                    )
                    continue
                _unpack_release_dir(unpacked, version, out_dir)
                return True
        except (urllib.error.HTTPError, urllib.error.URLError) as err:
            if not allow_missing:
                raise
            print(f'[release] GitHub Actions artifact fetch failed ({err}); continuing...')

    msg = (
        f'[release] No public GitHub Release published at https://github.com/{repo}/releases for {version} '
        'and no compatible CI release-assets artifact could be downloaded.'
    )
    if allow_missing:
        print(msg)
        print(
            '[release] Skipping release-inputs/ and sd-base/ for now; trigger '
            '.github/workflows/build-v2-baseline.yml or pass --release-dir later.'
        )
        return False
    raise SystemExit(msg)


def ensure_lzfse_tool(out_dir: Path, explicit_bin: Path | None) -> Path:
    if explicit_bin:
        if not explicit_bin.is_file():
            raise SystemExit(f'--lzfse-bin not found: {explicit_bin}')
        return explicit_bin
    tool = out_dir / 'tools/lzfse'
    if tool.is_file() and os.access(tool, os.X_OK):
        return tool
    cc = shutil.which('clang') or shutil.which('gcc')
    if not cc:
        raise SystemExit('clang or gcc is required to compile the Linux lzfse decoder')
    tarball = out_dir / 'downloads/lzfse-1.0.tar.gz'
    _download_file(LZFSE_URL, tarball, expected_sha256=LZFSE_SHA256)
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        _safe_extract_tar(tarball, tmp_path)
        src_dir = tmp_path / 'lzfse-lzfse-1.0/src'
        c_files = sorted(str(p) for p in src_dir.glob('*.c'))
        if not c_files:
            raise SystemExit(f'no C sources found under {src_dir}')
        tool.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([cc, '-O2', '-I', str(src_dir), *c_files, '-o', str(tool)], check=True)
    print(f'[tools] Compiled Linux lzfse decoder -> {tool}')
    return tool


def _asn1_der(data: bytes, at: int) -> tuple[int, int, int]:
    tag, length, at = data[at], data[at + 1], at + 2
    if length & 0x80:
        count = length & 0x7F
        length, at = int.from_bytes(data[at : at + count], 'big'), at + count
    return tag, at, length


def _im4p_payload(source: Path, *, expect_type: str, manifest_digest: str, lzfse_bin: Path | None = None) -> bytes:
    raw = source.read_bytes()
    got_digest = hashlib.sha384(raw).hexdigest()
    if got_digest != manifest_digest:
        raise SystemExit(f'{source}: SHA-384 {got_digest} != {manifest_digest}')
    _, at, total = _asn1_der(raw, 0)
    end, fields = at + total, []
    while at < end:
        tag, start, length = _asn1_der(raw, at)
        fields.append((tag, raw[start : start + length]))
        at = start + length
    if not fields or fields[0][1] != b'IM4P':
        raise SystemExit(f'{source}: not an IM4P')
    kind = fields[1][1].decode()
    if kind != expect_type:
        raise SystemExit(f'{source}: IM4P type {kind} != {expect_type}')
    payload = next(val for tag, val in fields[1:] if tag == 0x04)
    if lzfse_bin is not None:
        if payload[:4] not in (b'bvx2', b'bvx1', b'bvxn', b'bvx-'):
            raise SystemExit(f'{source}: expected LZFSE payload, got {payload[:4]!r}')
        with tempfile.TemporaryDirectory() as tmp:
            in_path = Path(tmp) / 'in.lzfse'
            out_path = Path(tmp) / 'out.bin'
            in_path.write_bytes(payload)
            subprocess.run([str(lzfse_bin), '-decode', '-i', str(in_path), '-o', str(out_path)], check=True)
            payload = out_path.read_bytes()
    return payload


def _thin_arm64(payload: bytes) -> bytes:
    if payload[:4] != b'\xca\xfe\xba\xbe':
        return payload
    count = struct.unpack_from('>I', payload, 4)[0]
    for i in range(count):
        cpu, _, offset, size, _ = struct.unpack_from('>iiIII', payload, 8 + 20 * i)
        if cpu == 0x0100000C:
            return payload[offset : offset + size]
    raise SystemExit('kernelcache has no arm64 slice')


def fetch_ipsw_21h461(out_dir: Path, lzfse_bin: Path) -> None:
    pins = _read_21h461_pins()
    ipsw_url = pins['url']
    members = pins['members']
    dl_dir = out_dir / 'downloads/ipsw-21H461'
    out_ipsw = out_dir / 'ipsw-21H461'
    dl_dir.mkdir(parents=True, exist_ok=True)
    out_ipsw.mkdir(parents=True, exist_ok=True)

    wanted = (
        ('kernelcache', 'krnl', 'kernelcache.decompressed', True, True),
        ('device_tree', 'dtre', 'device_tree.adt', True, False),
        ('static_trust_cache', 'trst', 'static_trust.trustcache', False, False),
        ('system_cryptex_trust_cache', 'trcs', 'system_cryptex_trust.trustcache', False, False),
        ('app_cryptex_trust_cache', 'trca', 'app_cryptex_trust.trustcache', False, False),
    )

    for role, fourcc, out_name, use_lzfse, thin in wanted:
        pin = members[role]
        raw_path = dl_dir / f'{role}.raw'
        inflated_path = dl_dir / f'{role}.im4p'

        need_download = True
        if raw_path.is_file() and hashlib.sha256(raw_path.read_bytes()).hexdigest() == pin['sha256']:
            need_download = False
        if need_download:
            start = pin['offset']
            end = start + pin['stored_size'] - 1
            print(f'[ipsw] Range-fetching {role} ({pin["stored_size"]} bytes)...')
            raw = _http_get(ipsw_url, headers={'Range': f'bytes={start}-{end}'})
            if len(raw) != pin['stored_size']:
                raise SystemExit(f'{role}: expected {pin["stored_size"]} bytes, got {len(raw)}')
            got_raw = hashlib.sha256(raw).hexdigest()
            if got_raw != pin['sha256']:
                raise SystemExit(f'{role}: stored sha256 mismatch ({got_raw} != {pin["sha256"]})')
            raw_path.write_bytes(raw)
        else:
            raw = raw_path.read_bytes()

        content = zlib.decompress(raw, -zlib.MAX_WBITS) if pin['deflated'] else raw
        got_content = hashlib.sha256(content).hexdigest()
        if got_content != pin['content_sha256']:
            raise SystemExit(f'{role}: content sha256 mismatch ({got_content} != {pin["content_sha256"]})')
        inflated_path.write_bytes(content)

        payload = _im4p_payload(
            inflated_path,
            expect_type=fourcc,
            manifest_digest=pin['manifest_digest'],
            lzfse_bin=lzfse_bin if use_lzfse else None,
        )
        if thin:
            payload = _thin_arm64(payload)
            want_kcache = pins['derived']['kernelcache_sha256']
            got_kcache = hashlib.sha256(payload).hexdigest()
            if got_kcache != want_kcache:
                raise SystemExit(f'{out_name}: sha256 mismatch ({got_kcache} != {want_kcache})')
        (out_ipsw / out_name).write_bytes(payload)
        print(f'[ipsw] Ready {out_ipsw / out_name} ({len(payload)} bytes)')


def _fdt_root_strings(dtb: bytes) -> dict[str, list[str]]:
    """Read root-node string/stringlist properties from an FDT binary without external dtc."""
    if len(dtb) < 40 or struct.unpack_from('>I', dtb, 0)[0] != FDT_MAGIC:
        return {}
    totalsize, off_struct, off_strings, _, _, _, _, _, size_strings, _ = struct.unpack_from('>10I', dtb, 4)
    if totalsize > len(dtb):
        return {}
    strings = dtb[off_strings : off_strings + size_strings]
    pos = off_struct
    depth = 0
    props: dict[str, list[str]] = {}
    while pos + 4 <= len(dtb):
        token = struct.unpack_from('>I', dtb, pos)[0]
        pos += 4
        if token == 1:  # FDT_BEGIN_NODE
            end = dtb.index(b'\0', pos)
            pos = ((end + 1) + 3) & ~3
            depth += 1
        elif token == 2:  # FDT_END_NODE
            depth -= 1
            if depth == 0:
                break
        elif token == 3:  # FDT_PROP
            plen, nameoff = struct.unpack_from('>II', dtb, pos)
            pos += 8
            val = dtb[pos : pos + plen]
            pos = (pos + plen + 3) & ~3
            if depth == 1 and nameoff < len(strings):
                pname = strings[nameoff : strings.index(b'\0', nameoff)].decode('ascii', errors='replace')
                if pname in ('compatible', 'model'):
                    props[pname] = [s.decode('ascii', errors='replace') for s in val.split(b'\0') if s]
        elif token == 4:  # FDT_NOP
            continue
        elif token == 9:  # FDT_END
            break
        else:
            break
    return props


def _resolve_dtimg_source(explicit_url: str | None) -> tuple[str, str | None]:
    if explicit_url:
        return explicit_url, None
    try:
        builds = json.loads(_http_get(LINEAGE_BUILDS_API))
        if isinstance(builds, list) and builds:
            for item in builds[0].get('files', []):
                if item.get('filename') == 'nx-plat.dtimg':
                    return item['url'], item.get('sha256')
    except (urllib.error.URLError, KeyError, ValueError):
        pass
    return DEFAULT_DTIMG_URL, DEFAULT_DTIMG_SHA256


def fetch_and_extract_iowa_dtb(out_dir: Path, explicit_url: str | None) -> None:
    dtimg_path = out_dir / 'downloads/nx-plat.dtimg'
    if (
        not explicit_url
        and dtimg_path.is_file()
        and hashlib.sha256(dtimg_path.read_bytes()).hexdigest() == DEFAULT_DTIMG_SHA256
    ):
        print(f'[dtb] Using verified cached {dtimg_path}...')
    else:
        url, expected_sha256 = _resolve_dtimg_source(explicit_url)
        print(f'[dtb] Fetching Switchroot nx-plat.dtimg from {url}...')
        _download_file(url, dtimg_path, expected_sha256=expected_sha256)
    data = dtimg_path.read_bytes()

    magic, total_size, hdr_size, entry_size, count, entries_off, page_size, version = struct.unpack_from('>8I', data, 0)
    if magic != DT_TABLE_MAGIC or hdr_size != 32 or entry_size != 32 or total_size > len(data):
        raise SystemExit(f'{dtimg_path}: invalid dtimg header (magic={magic:#x})')
    print(f'[dtb] dtimg v{version}: {count} entries, page_size={page_size}, total_size={total_size}')

    iowa_candidates: list[tuple[int, int, int, bytes, dict[str, list[str]]]] = []
    for idx in range(count):
        dt_size, dt_offset, board_id, rev, *_ = struct.unpack_from('>8I', data, entries_off + idx * entry_size)
        dtb = data[dt_offset : dt_offset + dt_size]
        if len(dtb) < 40 or struct.unpack_from('>I', dtb, 0)[0] != FDT_MAGIC:
            raise SystemExit(f'dtimg entry {idx}: missing FDT magic')
        fdt_total = struct.unpack_from('>I', dtb, 4)[0]
        if fdt_total != len(dtb):
            raise SystemExit(f'dtimg entry {idx}: FDT totalsize {fdt_total} != entry size {len(dtb)}')
        props = _fdt_root_strings(dtb)
        compat = props.get('compatible', [])
        model = props.get('model', [])
        sha = hashlib.sha256(dtb).hexdigest()
        oled_note = ' (matches pinned oled-sku3.dtb)' if sha == OLED_DTB_SHA256 else ''
        print(
            f'  entry[{idx}]: id={board_id:#x} rev={rev:#x} size={len(dtb)} '
            f'compatible={compat} model={model}{oled_note}'
        )
        compat_joined = ' '.join(compat).lower()
        if idx == 1 or ('tegra210b01' in compat_joined and any(k in compat_joined for k in ('iowa', 'odin', 'modin'))):
            iowa_candidates.append((idx, board_id, rev, dtb, props))

    # Prefer entry index 1 when it matches tegra210b01 and is not OLED/Lite.
    selected = None
    for cand in iowa_candidates:
        idx, _, _, _, props = cand
        compat_joined = ' '.join(props.get('compatible', [])).lower()
        if any(bad in compat_joined for bad in ('fric', 'aula', 'vali', 'hoag')):
            continue
        if 'tegra210b01' in compat_joined:
            selected = cand
            if idx == 1:
                break

    if not selected:
        raise SystemExit('Could not find a non-OLED/non-Lite tegra210b01 Iowa DTB entry in nx-plat.dtimg')

    idx, board_id, rev, iowa_dtb, props = selected
    if len(iowa_dtb) >= FDT_MAX_BYTES:
        raise SystemExit(f'Iowa DTB entry[{idx}] is {len(iowa_dtb)} bytes, exceeds {FDT_MAX_BYTES:#x}')

    out_dtb = out_dir / 'iowa.dtb'
    out_dtb.write_bytes(iowa_dtb)
    sha = hashlib.sha256(iowa_dtb).hexdigest()
    print(
        f'[dtb] Wrote {out_dtb} from entry[{idx}] (id={board_id:#x} rev={rev:#x}, '
        f'{len(iowa_dtb)} bytes, sha256={sha})'
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--out', type=Path, default=REPO_ROOT / 'build-inputs', help='staging output directory')
    parser.add_argument('--release-dir', type=Path, help='local dir containing SHA256SUMS, image-inputs.tar, sd.zip')
    parser.add_argument('--release-version', default=None, help='release tag/version (default from MODULE.bazel)')
    parser.add_argument('--release-repo', default='brunostjohn/ios-on-switch-lmao', help='GitHub owner/repo')
    parser.add_argument('--allow-missing-release', action='store_true', help='continue if no GitHub Release exists')
    parser.add_argument('--dtimg-url', help='override Switchroot nx-plat.dtimg URL')
    parser.add_argument('--lzfse-bin', type=Path, help='existing Linux lzfse CLI binary')
    parser.add_argument('--skip-release', action='store_true')
    parser.add_argument('--skip-ipsw', action='store_true')
    parser.add_argument('--skip-dtb', action='store_true')
    args = parser.parse_args()

    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    version = args.release_version or _read_module_version()

    has_release = False
    if not args.skip_release:
        has_release = fetch_release(
            repo=args.release_repo,
            version=version,
            out_dir=out_dir,
            local_dir=args.release_dir.resolve() if args.release_dir else None,
            allow_missing=args.allow_missing_release,
        )

    if not args.skip_ipsw:
        lzfse_bin = ensure_lzfse_tool(out_dir, args.lzfse_bin)
        fetch_ipsw_21h461(out_dir, lzfse_bin)

    if not args.skip_dtb:
        fetch_and_extract_iowa_dtb(out_dir, args.dtimg_url)

    print('\nStaging complete under', out_dir)
    if not has_release and not args.skip_release:
        print('Note: release-inputs/ and sd-base/ await a published release or GitHub Actions release-assets download.')


if __name__ == '__main__':
    main()
