"""Shared semantic library-domain and unit router driven by gpu/seed/units.bzl's JSON spec."""

from __future__ import annotations

import hashlib
import json
import re
from collections.abc import Mapping, Set
from dataclasses import dataclass
from pathlib import Path
from urllib.parse import unquote

LIB_RE = re.compile(r'(?:^| )lib=(\S+)')
LIB_STRIP_RE = re.compile(r' lib=\S+')
AS_STRIP_RE = re.compile(r' as=\S+')
INSTALLED_APP_RE = re.compile(
    r'^/private/var/containers/Bundle/Application/'
    r'[0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}/([^/\s]+\.app/.+)$'
)


@dataclass(frozen=True)
class UnitSpec:
    name: str
    domain: str


@dataclass(frozen=True)
class DomainSpec:
    kind: str
    rules: tuple[tuple[str, tuple[str, ...]], ...]
    app_prefixes: tuple[str, ...]
    other_strip_prefixes: tuple[str, ...]
    domain_units: dict[str, tuple[str, ...]]
    units: tuple[UnitSpec, ...]
    unit_to_domain: dict[str, str]

    @property
    def unit_names(self) -> list[str]:
        return [u.name for u in self.units]

    @classmethod
    def from_dict(cls, data: Mapping[str, object]) -> DomainSpec:
        rules = tuple((str(entry['domain']), tuple(str(p) for p in entry['prefixes'])) for entry in data['rules'])
        app_prefixes = tuple(str(p) for p in data['app_prefixes'])
        other_strip = tuple(str(p) for p in data['other_strip_prefixes'])
        domain_units = {str(d): tuple(str(u) for u in names) for d, names in data['domain_units'].items()}
        units = tuple(UnitSpec(str(entry['name']), str(entry['domain'])) for entry in data['units'])
        unit_to_domain = {u.name: u.domain for u in units}
        return cls(
            kind=str(data['kind']),
            rules=rules,
            app_prefixes=app_prefixes,
            other_strip_prefixes=other_strip,
            domain_units=domain_units,
            units=units,
            unit_to_domain=unit_to_domain,
        )

    @classmethod
    def from_json(cls, path: Path) -> DomainSpec:
        return cls.from_dict(json.loads(path.read_text()))


def normalize_device_path(path: str) -> str:
    """Normalize cryptex/var/installed-app container paths to their crawled tree/root/ spelling."""
    path = unquote(path)
    if path.startswith('/System/Cryptexes/OS/'):
        path = path[len('/System/Cryptexes/OS') :]
    if path.startswith('/var/'):
        path = '/private' + path
    installed = INSTALLED_APP_RE.fullmatch(path)
    if installed:
        return '/private/var/staged_system_apps/' + installed.group(1)
    return path


def _sort_letter(device_path: str, strip_prefixes: tuple[str, ...]) -> str:
    for prefix in strip_prefixes:
        if device_path.startswith(prefix):
            rest = device_path[len(prefix) :]
            return rest[0].lower() if rest else 'z'
    for part in device_path.split('/'):
        if part:
            return part[0].lower()
    return 'z'


def classify_root_path(device_path: str, spec: DomainSpec) -> str:
    """Classify a device filesystem path (leading '/') into its semantic library domain."""
    normalized = normalize_device_path(device_path)
    for prefix in spec.app_prefixes:
        if normalized.startswith(prefix):
            return 'apps'
    for domain, prefixes in spec.rules:
        for prefix in prefixes:
            if normalized.startswith(prefix):
                return domain
    ch = _sort_letter(normalized, spec.other_strip_prefixes)
    return 'other_a_m' if 'a' <= ch <= 'm' else 'other_n_z'


def extract_libs(line: str) -> list[str]:
    """Return every lib= value referenced anywhere in a corpus/plan line."""
    return LIB_RE.findall(line)


def classify_library(
    lib: str,
    spec: DomainSpec,
    *,
    embedded_shas: Set[str] = frozenset(),
    root_sha_to_domain: Mapping[str, str] | None = None,
    device_data_shas: Set[str] = frozenset(),
    app_paths: Set[str] = frozenset(),
) -> str:
    """Map one `lib=` token (filesystem path or `data:<sha256>`) to its semantic domain."""
    if lib.startswith('data:'):
        sha = lib[5:]
        if sha in embedded_shas and 'embedded' in spec.domain_units:
            return 'embedded'
        if root_sha_to_domain and sha in root_sha_to_domain:
            domain = root_sha_to_domain[sha]
            if domain in spec.domain_units:
                return domain
        if sha in device_data_shas:
            return 'device_data'
        return 'device_data'
    normalized = normalize_device_path(lib)
    if normalized in app_paths and 'apps' in spec.domain_units:
        return 'apps'
    domain = classify_root_path(normalized, spec)
    if domain not in spec.domain_units:
        return 'cross_lib'
    return domain


def line_domain(
    line: str,
    spec: DomainSpec,
    *,
    embedded_shas: Set[str] = frozenset(),
    root_sha_to_domain: Mapping[str, str] | None = None,
    device_data_shas: Set[str] = frozenset(),
    app_paths: Set[str] = frozenset(),
) -> str:
    """Return the single semantic domain owning all libraries referenced by `line`, else `cross_lib`."""
    libs = extract_libs(line)
    if not libs:
        return 'quartzcore'
    domains = {
        classify_library(
            lib,
            spec,
            embedded_shas=embedded_shas,
            root_sha_to_domain=root_sha_to_domain,
            device_data_shas=device_data_shas,
            app_paths=app_paths,
        )
        for lib in libs
    }
    if len(domains) == 1:
        return next(iter(domains))
    return 'cross_lib'


def pack_subkey(line: str) -> str:
    """Canonical shader specialization key for sub-partitioning large pack domains (CA, RenderBox).

    Groups all target/blend/attachment states of one specialized fragment shader into the same unit while
    splitting parameterized ubershaders (e.g. Core Animation's fixed_frag_lph_cph) cleanly by constants.
    """
    parts = line.split(' | ')
    if line.startswith('R ') and len(parts) >= 3:
        frag = ' '.join(AS_STRIP_RE.sub('', LIB_STRIP_RE.sub('', parts[2])).split())
        if frag and frag != 'f -':
            return frag
        vert = ' '.join(AS_STRIP_RE.sub('', LIB_STRIP_RE.sub('', parts[1])).split())
        return vert or line
    if line.startswith('D '):
        for part in parts[1:]:
            if part.startswith('k '):
                kern = ' '.join(AS_STRIP_RE.sub('', LIB_STRIP_RE.sub('', part)).split())
                if kern:
                    return kern
    return line


_UNIT_LIBRARY_DOMAIN = {
    'quartzcore_hot': 'quartzcore',
    'quartzcore_manifest': 'quartzcore',
    'renderbox_hot': 'renderbox',
}


def verify_routing(
    line: str,
    unit_name: str,
    spec: DomainSpec,
    *,
    embedded_shas: Set[str] = frozenset(),
    root_sha_to_domain: Mapping[str, str] | None = None,
    device_data_shas: Set[str] = frozenset(),
    app_paths: Set[str] = frozenset(),
) -> None:
    """Fail immediately if `line` references any library outside `unit_name`'s declared Bazel domain."""
    unit_domain = spec.unit_to_domain.get(unit_name)
    if unit_domain is None:
        raise ValueError(f'unknown compilation unit {unit_name!r}')
    if unit_domain == 'own':
        raise ValueError(f'corpus line routed to driver-own unit {unit_name!r}: {line[:160]}')
    if unit_domain == 'cross_lib':
        return
    expected_domain = _UNIT_LIBRARY_DOMAIN.get(unit_domain, unit_domain)
    libs = extract_libs(line)
    if not libs:
        if expected_domain != 'quartzcore':
            raise ValueError(
                f'implicit QuartzCore line routed to unit {unit_name!r} (domain {unit_domain!r}): {line[:160]}'
            )
        return
    for lib in libs:
        lib_domain = classify_library(
            lib,
            spec,
            embedded_shas=embedded_shas,
            root_sha_to_domain=root_sha_to_domain,
            device_data_shas=device_data_shas,
            app_paths=app_paths,
        )
        if lib_domain != expected_domain:
            raise ValueError(
                f'unit {unit_name!r} (domain {unit_domain!r}) cannot stage library {lib!r} '
                f'(domain {lib_domain!r}): {line[:160]}'
            )


def route_line(
    line: str,
    spec: DomainSpec,
    subkey: str,
    *,
    embedded_shas: Set[str] = frozenset(),
    root_sha_to_domain: Mapping[str, str] | None = None,
    device_data_shas: Set[str] = frozenset(),
    app_paths: Set[str] = frozenset(),
    domain_override: str | None = None,
) -> str:
    """Route `line` to its deterministic semantic unit and assert its libraries stay within that domain."""
    domain = line_domain(
        line,
        spec,
        embedded_shas=embedded_shas,
        root_sha_to_domain=root_sha_to_domain,
        device_data_shas=device_data_shas,
        app_paths=app_paths,
    )
    if domain_override is not None and domain != 'cross_lib':
        domain = domain_override
    candidates = spec.domain_units[domain]
    if len(candidates) == 1:
        unit = candidates[0]
    else:
        slot = int.from_bytes(hashlib.sha256(subkey.encode()).digest()[:4], 'little') % len(candidates)
        unit = candidates[slot]
    verify_routing(
        line,
        unit,
        spec,
        embedded_shas=embedded_shas,
        root_sha_to_domain=root_sha_to_domain,
        device_data_shas=device_data_shas,
        app_paths=app_paths,
    )
    return unit
