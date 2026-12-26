import contextlib
import json
import os
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from collections.abc import Iterator
from pathlib import Path
from typing import BinaryIO

from python.runfiles import runfiles

from drivers.SwitchBluetooth.firmware import payload_header

_RUNFILES = runfiles.Create()


def _qemu_path() -> str:
    path = _RUNFILES.Rlocation('qemu_arm/bin/qemu-system-arm', source_repo='')
    if not path or not os.access(path, os.X_OK):
        raise FileNotFoundError(f'qemu-system-arm not found in runfiles ({path})')
    return path


def _qmp_command(control: BinaryIO, name: str, arguments: dict[str, str] | None = None) -> str:
    message: dict[str, object] = {'execute': name}
    if arguments is not None:
        message['arguments'] = arguments
    control.write(json.dumps(message).encode() + b'\n')
    control.flush()
    while True:
        reply = json.loads(control.readline())
        if 'error' in reply:
            raise RuntimeError(reply)
        if 'return' in reply:
            return str(reply['return'])


def _read_words(memory: BinaryIO, address: int, count: int) -> tuple[int, ...]:
    memory.write(f'read {address:#x} {count * 4}\n'.encode())
    memory.flush()
    reply = memory.readline().decode().split()
    if len(reply) != 2 or reply[0] != 'OK':
        raise RuntimeError(reply)
    return struct.unpack(f'<{count}I', bytes.fromhex(reply[1][2:]))


@contextlib.contextmanager
def _run_cortex_m3(elf: Path, tmp: Path) -> Iterator[tuple[BinaryIO, BinaryIO]]:
    with socket.socket(socket.AF_UNIX) as qmp_srv, socket.socket(socket.AF_UNIX) as qtest_srv:
        for srv, name in ((qmp_srv, 'qmp'), (qtest_srv, 'qtest')):
            (tmp / name).unlink(missing_ok=True)
            srv.bind(str(tmp / name))
            srv.listen(1)
            srv.settimeout(15)
        proc = subprocess.Popen(
            [
                _qemu_path(),
                '-M',
                'mps2-an385',
                '-cpu',
                'cortex-m3',
                '-display',
                'none',
                '-serial',
                'none',
                '-monitor',
                'none',
                '-audio',
                'none',
                '-kernel',
                str(elf),
                '-qtest',
                f'unix:{tmp}/qtest',
                '-qmp',
                f'unix:{tmp}/qmp',
                '-S',
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        try:
            qmp_sock, _ = qmp_srv.accept()
            qtest_sock, _ = qtest_srv.accept()
            with qmp_sock, qtest_sock:
                qmp_sock.settimeout(10)
                qtest_sock.settimeout(10)
                with qmp_sock.makefile('rwb', buffering=0) as qmp, qtest_sock.makefile('rwb', buffering=0) as qtest:
                    json.loads(qmp.readline())
                    _qmp_command(qmp, 'qmp_capabilities')
                    yield qmp, qtest
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            if proc.stderr:
                proc.stderr.close()


class SwitchBtFwCpuTest(unittest.TestCase):
    def test_cortex_m3_offloads(self) -> None:
        elf = Path('drivers/SwitchBluetooth/firmware/fw_cpu.elf')
        symbols = payload_header.switch_bt_symbols(elf.read_bytes())
        result_addr = symbols['switch_bt_test_result']

        with tempfile.TemporaryDirectory() as td, _run_cortex_m3(elf, Path(td)) as (qmp, qtest):
            _qmp_command(qmp, 'cont')
            deadline = time.monotonic() + 5.0
            words = (0, 0, 0, 0, 0)
            while time.monotonic() < deadline:
                words = _read_words(qtest, result_addr, 5)
                if words[0] in (0x50415353, 0x4641494C):
                    break
                time.sleep(0.01)
            magic, passed, fail_code, detail0, detail1 = words
            self.assertEqual(
                magic,
                0x50415353,
                f'Cortex-M3 test did not pass: magic={magic:#x} passed={passed} fail={fail_code} '
                f'd0={detail0:#x} d1={detail1:#x}',
            )
            self.assertEqual(fail_code, 0)
            self.assertEqual(passed, 4)


if __name__ == '__main__':
    unittest.main()
