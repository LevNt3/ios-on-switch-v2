import sys
from pathlib import Path

from kits.SwitchElfPayload.elf_payload import elf32_symbols as switch_a3_symbols
from kits.SwitchElfPayload.elf_payload import format_c_byte_array


def switch_a3_header(elf: bytes, binary: bytes, *, candidate: bool = False) -> str:
    symbols = switch_a3_symbols(elf)
    begin = symbols['switch_a3_island_start']
    end = symbols['switch_a3_island_end']
    maximum = 45056 if candidate else 8192
    if begin != 0x20E7DC or not 0 < end - begin <= maximum or end & 3:
        raise ValueError('payload exceeds the pinned persistent island')
    if not 0 < len(binary) <= end - begin:
        raise ValueError('payload binary exceeds its reserved memory')
    names = ('heap_init', 'attach', 'rx_entry', 'state')
    if candidate:
        names += (
            'tx_entry',
            'tx_radio_status',
            'pm_status_entry',
            'channel_gate',
            'pm_prepare_entry',
            'pm_submit_entry',
            'pm_set_entry',
            'early_attach',
            'auth_tx_hook',
            'eapol_rx_hook',
            'rsn_build_hook',
            'rsn_calc_hook',
            'rsn_parse_hook',
            'chanim_close_guard',
            'en0_pktfetch_hook',
            'en0_rx_hook',
        )
    entries = {name: symbols['switch_a3_' + name] & ~1 for name in names}
    if any(not begin <= value < end for value in entries.values()) or entries['state'] + 64 > end:
        raise ValueError('payload entry or state lies outside reserved memory')
    data = binary.ljust(end - begin, b'\0')
    guard = 'SWITCH_WLAN_A3_CANDIDATE_PAYLOAD_H' if candidate else 'SWITCH_WLAN_A3_PAYLOAD_H'
    prefix = 'switch_wlan_a3_candidate' if candidate else 'switch_wlan_a3'
    lines = [f'#ifndef {guard}', f'#define {guard}', '#include <stdint.h>']
    for name, value in {'begin': begin, 'end': end, **entries}.items():
        lines.append(f'static const uint32_t {prefix}_{name} = 0x{value:x};')
    lines.append(f'static const uint8_t {prefix}_payload[] = {{')
    lines.extend(format_c_byte_array(data))
    return '\n'.join([*lines, '};', '#endif', ''])


if __name__ == '__main__':
    elf_path, binary_path, header_path = map(Path, sys.argv[1:4])
    header_path.write_text(
        switch_a3_header(elf_path.read_bytes(), binary_path.read_bytes(), candidate=sys.argv[4:] == ['--candidate'])
    )
