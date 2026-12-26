#!/usr/bin/env python3
import argparse
import hashlib
import struct
import subprocess
from pathlib import Path

from elf_image import (
    R_AARCH64_ABS64,
    R_AARCH64_GLOB_DAT,
    R_AARCH64_JUMP_SLOT,
    R_AARCH64_RELATIVE,
    parse_elf,
)
from export_trie import build_exports_trie

PAGE_SIZE = 0x4000
MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
MH_DYLIB = 6
MH_NOUNDEFS = 0x1
MH_DYLDLINK = 0x4
MH_TWOLEVEL = 0x80
MH_NO_REEXPORTED_DYLIBS = 0x100000
LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xB
LC_LOAD_DYLIB = 0xC
LC_ID_DYLIB = 0xD
LC_SEGMENT_64 = 0x19
LC_UUID = 0x1B
LC_BUILD_VERSION = 0x32
LC_DYLD_EXPORTS_TRIE = 0x80000033
LC_DYLD_CHAINED_FIXUPS = 0x80000034
DYLD_CHAINED_PTR_64_OFFSET = 6
DYLD_CHAINED_IMPORT = 1
DYLD_CHAINED_PTR_START_NONE = 0xFFFF

SHIMMED_SYMBOLS = {
    '__cxa_atexit',
    '__cxa_finalize',
    '__errno',
    '__system_property_get',
    'arc4random',
    'chmod',
    'clock_gettime',
    'close',
    'dlclose',
    'dlopen',
    'dlsym',
    'flock',
    'free',
    'fstat',
    'ftruncate',
    'gettimeofday',
    'ioctl',
    'lstat',
    'malloc',
    'mkdir',
    'open',
    'pthread_create',
    'pthread_mutex_destroy',
    'pthread_mutex_init',
    'pthread_mutex_lock',
    'pthread_mutex_unlock',
    'pthread_once',
    'pthread_rwlock_destroy',
    'pthread_rwlock_init',
    'pthread_rwlock_rdlock',
    'pthread_rwlock_unlock',
    'pthread_rwlock_wrlock',
    'pthread_self',
    'read',
    'sleep',
    'socket',
    'strncpy',
    'umask',
    'unlink',
    'write',
}


def align_up(value, alignment):
    return (value + alignment - 1) & ~(alignment - 1)


def choose_shift(phdrs):
    rx_end = 0
    rw_start = None
    for segment in phdrs:
        if segment['flags'] & 2:
            rw_start = segment['vaddr'] if rw_start is None else min(rw_start, segment['vaddr'])
        else:
            rx_end = max(rx_end, segment['vaddr'] + segment['memsz'])
    if rw_start is None:
        raise ValueError('ELF has no writable segment')
    # ELF permits RX and RW in one 4 KiB page; Mach-O on iOS must separate them on 16 KiB pages.
    for shift in (0x3000, 0x4000, 0x5000, 0x6000):
        if ((rx_end + shift - 1) >> 14) < ((rw_start + shift) >> 14):
            return shift, align_up(rx_end + shift, PAGE_SIZE)
    raise ValueError('cannot separate ELF RX and RW segments on 16 KiB pages')


def pad8(data):
    return data + b'\x00' * ((-len(data)) % 8)


def dylib_command(command, name):
    encoded = name.encode() + b'\x00'
    body = struct.pack('<IIII', 24, 0, 0x00010000, 0x00010000) + encoded
    full = pad8(struct.pack('<II', command, 0) + body)
    return struct.pack('<II', command, len(full)) + full[8:]


def section64(sectname, segname, address, size, offset, alignment, flags):
    return struct.pack(
        '<16s16sQQIIIIIIII',
        sectname.encode().ljust(16, b'\x00')[:16],
        segname.encode().ljust(16, b'\x00')[:16],
        address,
        size,
        offset,
        alignment,
        0,
        0,
        flags,
        0,
        0,
        0,
    )


def segment64(name, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, sections):
    command = struct.pack(
        '<II16sQQQQIIII',
        LC_SEGMENT_64,
        72 + 80 * len(sections),
        name.encode().ljust(16, b'\x00')[:16],
        vmaddr,
        vmsize,
        fileoff,
        filesize,
        maxprot,
        initprot,
        len(sections),
        0,
    )
    return command + b''.join(sections)


def convert(elf_path, out_path, install_name, shim_dylib, platform):
    data = Path(elf_path).read_bytes()
    phdrs, syms, relas, initializers = parse_elf(data)
    shift, text_size = choose_shift(phdrs)
    max_va = max(segment['vaddr'] + segment['memsz'] + shift for segment in phdrs)
    data_size = align_up(max_va - text_size, PAGE_SIZE)
    image = bytearray(text_size + data_size)
    rx_exec_start = None
    rx_exec_end = 0
    for segment in phdrs:
        destination = segment['vaddr'] + shift
        source = segment['offset']
        image[destination : destination + segment['filesz']] = data[source : source + segment['filesz']]
        if segment['flags'] & 1:
            rx_exec_start = destination if rx_exec_start is None else min(rx_exec_start, destination)
            rx_exec_end = max(rx_exec_end, destination + segment['filesz'])
    if rx_exec_start is None:
        raise ValueError('ELF has no executable segment')

    import_ordinals = {}
    import_names = []
    fixups_by_page = {}
    unimpl_count = 0

    def import_ordinal(name):
        if name not in import_ordinals:
            import_ordinals[name] = len(import_names)
            import_names.append(name)
        return import_ordinals[name]

    for r_off, r_type, r_sym, addend in relas:
        address = r_off + shift
        if not text_size <= address < text_size + data_size or address & 7:
            raise ValueError(f'unsupported relocation address 0x{address:x}')
        segment_offset = address - text_size
        page = segment_offset // PAGE_SIZE
        offset = segment_offset % PAGE_SIZE
        if r_type == R_AARCH64_RELATIVE:
            entry = (offset, 'rebase', (addend + shift) & ((1 << 36) - 1), 0)
        elif r_type in (R_AARCH64_ABS64, R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT):
            symbol = syms[r_sym]
            if symbol['shndx']:
                entry = (offset, 'rebase', (symbol['value'] + addend + shift) & ((1 << 36) - 1), 0)
            else:
                name = symbol['name']
                if name in SHIMMED_SYMBOLS:
                    macho_name = f'_switch_bionic_{name}'
                else:
                    macho_name = '_switch_bionic_unimpl'
                    unimpl_count += 1
                entry = (offset, 'bind', import_ordinal(macho_name), 0)
        else:
            raise ValueError(f'unsupported relocation type {r_type} at 0x{r_off:x}')
        if entry is not None:
            fixups_by_page.setdefault(page, []).append(entry)

    page_starts = []
    for page in range(data_size // PAGE_SIZE):
        entries = sorted(fixups_by_page.get(page, []))
        page_starts.append(DYLD_CHAINED_PTR_START_NONE if not entries else entries[0][0])
        for index, (offset, kind, value, addend) in enumerate(entries):
            if index + 1 < len(entries):
                delta = entries[index + 1][0] - offset
                if delta < 8 or delta & 3 or delta // 4 >= 4096:
                    raise ValueError('relocation chain stride cannot be encoded')
                next_offset = delta // 4
            else:
                next_offset = 0
            if kind == 'rebase':
                encoded = value | (next_offset << 51)
            else:
                encoded = value | (addend << 24) | (next_offset << 51) | (1 << 63)
            struct.pack_into('<Q', image, text_size + page * PAGE_SIZE + offset, encoded)

    starts_offset = 32
    segment_info_offset = 16
    segment_size = align_up(22 + 2 * (data_size // PAGE_SIZE), 4)
    starts_in_segment = struct.pack(
        '<IHHQIH',
        segment_size,
        PAGE_SIZE,
        DYLD_CHAINED_PTR_64_OFFSET,
        text_size,
        0,
        data_size // PAGE_SIZE,
    )
    starts_in_segment += b''.join(struct.pack('<H', start) for start in page_starts)
    starts_in_segment += b'\x00' * (segment_size - len(starts_in_segment))
    starts_blob = struct.pack('<IIII', 3, 0, segment_info_offset, 0) + starts_in_segment
    imports_offset = align_up(starts_offset + len(starts_blob), 4)
    symbol_strings = bytearray(b'\x00')
    imports_blob = bytearray()
    for name in import_names:
        name_offset = len(symbol_strings)
        symbol_strings += name.encode() + b'\x00'
        imports_blob += struct.pack('<I', 1 | ((name_offset & 0x7FFFFF) << 9))
    symbols_offset = imports_offset + len(imports_blob)
    fixups_blob = bytearray(starts_offset)
    struct.pack_into(
        '<IIIIIII',
        fixups_blob,
        0,
        0,
        starts_offset,
        imports_offset,
        symbols_offset,
        len(import_names),
        DYLD_CHAINED_IMPORT,
        0,
    )
    fixups_blob += starts_blob
    fixups_blob += b'\x00' * (imports_offset - len(fixups_blob))
    fixups_blob += imports_blob + symbol_strings
    fixups_blob += b'\x00' * ((-len(fixups_blob)) % 8)

    exports = []
    seen = set()
    for symbol in syms:
        if symbol['shndx'] and symbol['name'] and symbol['bind'] in (1, 2):
            name = ('_' + symbol['name'].split('@', 1)[0]).encode()
            if name not in seen:
                seen.add(name)
                exports.append((name, symbol['value'] + shift))
    exports_blob = build_exports_trie(exports)

    guard_ordinal = import_ordinal('_switch_bionic_stack_guard')
    guard_stub = align_up(
        max(segment['vaddr'] + segment['filesz'] + shift for segment in phdrs if segment['flags'] & 1), 16
    )
    code = bytearray()
    code += struct.pack('<I', 0xA9BF7BFD)  # stp x29, x30, [sp, #-16]!
    code += struct.pack('<I', 0x910003FD)  # add x29, sp, #0
    code += struct.pack('<I', 0xA90153F3)  # stp x19, x20, [sp, #16]
    code += struct.pack('<I', 0xAA0003F3)  # mov x19, x0
    code += struct.pack('<I', 0x94000000 | (guard_ordinal & 0x03FFFFFF))
    code += struct.pack('<I', 0xAA0003F4)  # mov x20, x0
    code += struct.pack('<I', 0xAA1303E0)  # mov x0, x19
    code += struct.pack('<I', 0xA94153F3)  # ldp x19, x20, [sp, #16]
    code += struct.pack('<I', 0xA8C17BFD)  # ldp x29, x30, [sp], #16
    code += struct.pack('<I', 0xD65F03C0)  # ret
    if guard_stub + len(code) > text_size or any(image[guard_stub : guard_stub + len(code)]):
        raise ValueError('no free executable padding for the stack-guard thunk')
    image[guard_stub : guard_stub + len(code)] = code
    for segment in phdrs:
        if not (segment['flags'] & 1):
            continue
        for address in range(segment['vaddr'], segment['vaddr'] + segment['filesz'], 4):
            if (
                struct.unpack_from('<I', data, segment['offset'] + address - segment['vaddr'])[0] & 0xFFE00000
                != 0xD5300000
            ):
                continue
            next_instruction = struct.unpack_from('<I', data, segment['offset'] + address - segment['vaddr'] + 4)[0]
            if next_instruction & 0xFFC00000 != 0xF9400000 or ((next_instruction >> 10) & 0xFFF) != 0x28:
                continue
            # mrs xN, TPIDR_EL0; ldr xN, [xN, #0x28] becomes a call to the shim's per-thread
            # stack-guard accessor. This is Bionic's stack-protector ABI, not Darwin's TPIDR layout.
            delta = guard_stub - (address + shift)
            if delta % 4 or not -(1 << 27) <= delta < (1 << 27):
                raise ValueError('Bionic stack-guard thunk is out of BL range')
            struct.pack_into('<I', image, address + shift, 0x94000000 | ((delta // 4) & 0x03FFFFFF))
            struct.pack_into('<I', image, address + shift + 4, 0xD65F03C0)

    text_section = section64('__text', '__TEXT', rx_exec_start, text_size - rx_exec_start, rx_exec_start, 2, 0x80000400)
    data_content_size = max_va - text_size
    data_section = section64('__data', '__DATA', text_size, data_content_size, text_size, 3, 0)
    sections = [text_section, data_section]
    if initializers:
        # dyld walks __mod_init_func as an array of function pointers. Put it in the data segment's
        # existing trailing padding so all image offsets and segment sizes stay unchanged.
        mod_init_address = align_up(text_size + data_size - len(initializers) * 8, 8)
        for index, address in enumerate(initializers):
            struct.pack_into('<Q', image, mod_init_address + index * 8, address + shift)
        sections.append(
            section64('__mod_init_func', '__DATA', mod_init_address, len(initializers) * 8, mod_init_address, 3, 0)
        )

    linkedit_offset = text_size + data_size
    fixups_offset = linkedit_offset
    exports_offset = fixups_offset + len(fixups_blob)
    strings_offset = exports_offset + len(exports_blob)
    strings_blob = b'\x00' * 8
    linkedit_blob = bytes(fixups_blob) + exports_blob + strings_blob
    linkedit_vmsize = align_up(len(linkedit_blob), PAGE_SIZE)
    if platform == 'macos':
        platform_id = 1
    elif platform == 'ios':
        platform_id = 2
    else:
        raise ValueError(platform)
    minos = 0x000E0000 if platform == 'macos' else 0x00110000
    commands = [
        segment64('__TEXT', 0, text_size, 0, text_size, 5, 5, sections[:1]),
        segment64('__DATA', text_size, data_size, text_size, data_size, 3, 3, sections[1:]),
        segment64('__LINKEDIT', linkedit_offset, linkedit_vmsize, linkedit_offset, len(linkedit_blob), 1, 1, []),
        dylib_command(LC_ID_DYLIB, install_name),
        struct.pack('<IIII', LC_DYLD_CHAINED_FIXUPS, 16, fixups_offset, len(fixups_blob)),
        struct.pack('<IIII', LC_DYLD_EXPORTS_TRIE, 16, exports_offset, len(exports_blob)),
        struct.pack('<IIIIII', LC_SYMTAB, 24, strings_offset, 0, strings_offset, len(strings_blob)),
        struct.pack('<II' + 'I' * 18, LC_DYSYMTAB, 80, *([0] * 18)),
        struct.pack('<II', LC_UUID, 24) + hashlib.sha256(data).digest()[:16],
        struct.pack('<IIIIII', LC_BUILD_VERSION, 24, platform_id, minos, minos, 0),
        dylib_command(LC_LOAD_DYLIB, shim_dylib),
        dylib_command(LC_LOAD_DYLIB, '/usr/lib/libSystem.B.dylib'),
    ]
    commands_blob = b''.join(commands)
    header = struct.pack(
        '<IIIIIIII',
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        0,
        MH_DYLIB,
        len(commands),
        len(commands_blob),
        MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL | MH_NO_REEXPORTED_DYLIBS,
        0,
    )
    if len(header) + len(commands_blob) > shift:
        raise ValueError('Mach-O load commands overflow the ELF header padding')
    image[: len(header)] = header
    image[len(header) : len(header) + len(commands_blob)] = commands_blob
    Path(out_path).write_bytes(image + linkedit_blob)
    print(f'{out_path}: exports={len(exports)} imports={len(import_names)} unimplemented-slots={unimpl_count}')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('elf', type=Path)
    parser.add_argument('out', type=Path)
    parser.add_argument('--install-name', required=True)
    parser.add_argument('--shim-dylib', required=True)
    parser.add_argument('--platform', choices=('macos', 'ios'), default='ios')
    parser.add_argument('--sha256')
    parser.add_argument('--codesign', action='store_true')
    parser.add_argument('--sign-identifier')
    parser.add_argument('--xcode-env')
    args = parser.parse_args()
    digest = hashlib.sha256(args.elf.read_bytes()).hexdigest()
    if args.sha256 and digest != args.sha256:
        raise SystemExit(f'{args.elf}: expected SHA-256 {args.sha256}, got {digest}')
    convert(args.elf, args.out, args.install_name, args.shim_dylib, args.platform)
    if args.codesign:
        env = None
        codesign = '/usr/bin/codesign'
        if args.xcode_env:
            import common

            env = common.environment(common.xcode_env(args.xcode_env))
            codesign = 'codesign'
        command = [codesign, '-f', '-s', '-', '--timestamp=none']
        if args.sign_identifier:
            command += ['--identifier', args.sign_identifier]
        subprocess.run([*command, str(args.out)], check=True, env=env)


if __name__ == '__main__':
    main()
