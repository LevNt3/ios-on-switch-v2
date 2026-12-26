import contextlib
import json
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from collections.abc import Callable, Iterable, Iterator, Sequence
from pathlib import Path
from typing import BinaryIO

from drivers.SwitchWLAN.firmware.tools.arm_tools import switch_tool

SWITCH_DONE_MAGIC = 0x53574133


def switch_qmp_command(control: BinaryIO, name: str, arguments: dict[str, str] | None = None) -> str:
    message = {'execute': name}
    if arguments is not None:
        message['arguments'] = arguments
    control.write(json.dumps(message).encode() + b'\n')
    while True:
        reply = json.loads(control.readline())
        if 'error' in reply:
            raise RuntimeError(reply)
        if 'return' in reply:
            return str(reply['return'])


def switch_read_bytes(memory: BinaryIO, address: int, size: int) -> bytes:
    memory.write(f'read {address:#x} {size}\n'.encode())
    reply = memory.readline().decode().split()
    if len(reply) != 2 or reply[0] != 'OK':
        raise RuntimeError(reply)
    return bytes.fromhex(reply[1][2:])


def switch_read_words(memory: BinaryIO, address: int, count: int) -> tuple[int, ...]:
    return struct.unpack(f'<{count}I', switch_read_bytes(memory, address, count * 4))


def switch_nm_symbols(elf: Path) -> dict[str, int]:
    nm = switch_tool('arm-none-eabi-nm')
    symbols = {}
    for line in subprocess.check_output([nm, str(elf)], text=True).splitlines():
        fields = line.split()
        if len(fields) == 3:
            symbols[fields[2]] = int(fields[0], 16)
    return symbols


def switch_thumb_branch(source: int, target: int, link: bool = False) -> bytes:
    displacement = (target & ~1) - source - 4
    if displacement & 1 or not -(1 << 24) <= displacement < 1 << 24:
        raise ValueError('Thumb branch outside range')
    value = displacement & 0x1FFFFFF
    sign, first, second = value >> 24, (value >> 23) & 1, (value >> 22) & 1
    return struct.pack(
        '<HH',
        0xF000 | (sign << 10) | ((value >> 12) & 0x3FF),
        (0xD000 if link else 0x9000)
        | ((~(first ^ sign) & 1) << 13)
        | ((~(second ^ sign) & 1) << 11)
        | ((value >> 1) & 0x7FF),
    )


def switch_assert_thumb_link(
    case: unittest.TestCase,
    elf: Path,
    symbols: Iterable[tuple[str, str]] = (),
    *,
    raw_patterns: Iterable[str] = (),
) -> str:
    disassembly = subprocess.check_output([switch_tool('arm-none-eabi-objdump'), '-d', str(elf)], text=True)
    case.assertNotIn('blx', disassembly)
    for name, address in symbols:
        case.assertRegex(disassembly, rf'\b{address} <{name}>')
    for pattern in raw_patterns:
        case.assertRegex(disassembly, pattern)
    return disassembly


@contextlib.contextmanager
def switch_qemu(arguments: list[str], path: Path) -> Iterator[tuple[socket.socket, socket.socket]]:
    """QEMU stopped before its first instruction, with its QMP monitor and qtest channel connected."""
    # QEMU connects to sockets that already listen, as QEMU's own libqtest starts it. A socket QEMU serves itself is on
    # disk from bind() but refuses connections until listen(), which a loaded machine makes long enough to hit.
    with socket.socket(socket.AF_UNIX) as qmp_server, socket.socket(socket.AF_UNIX) as qtest_server:
        for server, name in ((qmp_server, 'qmp'), (qtest_server, 'qtest')):
            (path / name).unlink(missing_ok=True)
            server.bind(str(path / name))
            server.listen(1)
            server.settimeout(15)
        proc = subprocess.Popen(
            [*arguments, '-qtest', f'unix:{path}/qtest', '-qmp', f'unix:{path}/qmp', '-S'],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        try:
            try:
                qmp, _ = qmp_server.accept()
                qtest, _ = qtest_server.accept()
            except TimeoutError:
                proc.kill()
                detail = proc.communicate()[1].decode()
                raise RuntimeError('QEMU did not connect its control sockets: ' + detail) from None
            with qmp, qtest:
                qmp.settimeout(10)
                qtest.settimeout(10)
                yield qmp, qtest
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            proc.stderr.close()


def switch_run_arm(
    qemu: str,
    elf: Path,
    path: Path,
    symbols: dict[str, int],
    reader: Callable[[socket.socket, socket.socket, dict[str, int]], tuple[int, ...]],
) -> tuple[int, ...]:
    arguments = [
        qemu,
        '-M',
        'versatilepb',
        '-cpu',
        'cortex-a15',
        '-m',
        '16M',
        '-display',
        'none',
        '-serial',
        'none',
        '-monitor',
        'none',
        '-audio',
        'none',
        '-device',
        f'loader,file={elf},cpu-num=0',
    ]
    with switch_qemu(arguments, path) as (qmp, qtest):
        return reader(qmp, qtest, symbols)


def switch_run_elf(
    elf: Path,
    done_sym: str,
    result_specs: Sequence[tuple[str, int]],
    *,
    timeout_s: float = 1.5,
    label: str = 'ARM',
    prefix: str = 'switch-a3-',
) -> tuple[int, ...]:
    symbols = switch_nm_symbols(elf)

    def reader(qmp: socket.socket, qtest: socket.socket, syms: dict[str, int]) -> tuple[int, ...]:
        with qmp.makefile('rwb', buffering=0) as control, qtest.makefile('rwb', buffering=0) as memory:
            json.loads(control.readline())
            switch_qmp_command(control, 'qmp_capabilities')
            deadline = time.monotonic() + timeout_s
            while True:
                switch_qmp_command(control, 'cont')
                time.sleep(0.05)
                switch_qmp_command(control, 'stop')
                done = switch_read_words(memory, syms[done_sym], 1) == (SWITCH_DONE_MAGIC,)
                if done or time.monotonic() >= deadline:
                    results: tuple[int, ...] = ()
                    for sym, count in result_specs:
                        results += switch_read_words(memory, syms[sym], count)
                    if done:
                        return results
                    registers = switch_qmp_command(control, 'human-monitor-command', {'command-line': 'info registers'})
                    raise AssertionError(f'{label} tests did not finish; results={results}; {registers}')

    with tempfile.TemporaryDirectory(prefix=prefix, dir='/private/tmp') as directory:
        return switch_run_arm(switch_tool('qemu-system-arm'), elf, Path(directory), symbols, reader)
