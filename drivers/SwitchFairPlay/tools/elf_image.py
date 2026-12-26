import struct

PT_LOAD = 1
SHT_RELA = 4
SHT_DYNSYM = 11
R_AARCH64_ABS64 = 257
R_AARCH64_GLOB_DAT = 1025
R_AARCH64_JUMP_SLOT = 1026
R_AARCH64_RELATIVE = 1027


def parse_elf(data):
    if data[:4] != b'\x7fELF' or data[4:6] != b'\x02\x01':
        raise ValueError('expected a little-endian ELF64 image')
    (
        _type,
        machine,
        _version,
        _entry,
        phoff,
        shoff,
        _flags,
        _ehsize,
        phentsize,
        phnum,
        shentsize,
        shnum,
        shstrndx,
    ) = struct.unpack_from('<HHIQQQIHHHHHH', data, 16)
    if machine != 183:
        raise ValueError(f'expected AArch64, got ELF machine {machine}')

    phdrs = []
    for index in range(phnum):
        ph = struct.unpack_from('<IIQQQQQQ', data, phoff + index * phentsize)
        if ph[0] == PT_LOAD:
            phdrs.append({'flags': ph[1], 'offset': ph[2], 'vaddr': ph[3], 'filesz': ph[5], 'memsz': ph[6]})

    shdrs = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]
    shstr_off = shdrs[shstrndx][4]

    def cstring(base, index):
        end = data.index(b'\x00', base + index)
        return data[base + index : end].decode('utf-8')

    dynsym_sh = None
    dynstr_off = None
    rela_sections = []
    initializers = []
    for section in shdrs:
        name = cstring(shstr_off, section[0])
        if section[1] == SHT_DYNSYM:
            dynsym_sh = section
        elif name == '.dynstr':
            dynstr_off = section[4]
        elif section[1] == SHT_RELA:
            rela_sections.append(section)
        elif name == '.init_array':
            offset, size = section[4], section[5]
            initializers = [struct.unpack_from('<Q', data, offset + i)[0] for i in range(0, size, 8)]
    if dynsym_sh is None or dynstr_off is None:
        raise ValueError('ELF dynamic symbols or strings are missing')

    syms = []
    sym_off, sym_sz, sym_entsz = dynsym_sh[4], dynsym_sh[5], dynsym_sh[9]
    for offset in range(0, sym_sz, sym_entsz):
        st_name, st_info, _other, shndx, value, size = struct.unpack_from('<IBBHQQ', data, sym_off + offset)
        syms.append(
            {
                'name': cstring(dynstr_off, st_name),
                'bind': st_info >> 4,
                'type': st_info & 0xF,
                'shndx': shndx,
                'value': value,
                'size': size,
            }
        )

    relas = []
    for section in rela_sections:
        offset, size, entry_size = section[4], section[5], section[9]
        for index in range(0, size, entry_size):
            r_off, r_info, addend = struct.unpack_from('<QQq', data, offset + index)
            relas.append((r_off, r_info & 0xFFFFFFFF, r_info >> 32, addend))
    return phdrs, syms, relas, initializers
